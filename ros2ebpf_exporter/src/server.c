// SPDX-License-Identifier: Apache-2.0
/*
 * Connections of a single-threaded loop (#20).
 *
 * Every accepted socket is non-blocking and waits in one epoll set with its own input and output
 * buffer, so the loop never waits for a peer: not for one that keeps its connection open between
 * requests (`ros2 ebpf monitor`), not for one that connects and stays silent, not for one that
 * does not read its response. The protocol of a listener is one function from the bytes received
 * to the bytes to send (ros2ebpf_request_fn).
 *
 * The epoll fd of the server is itself pollable: the caller waits for it next to its other
 * descriptors and calls ros2ebpf_server_poll() when it is readable. A timerfd in the same set
 * wakes the caller for the connection whose request or response stopped making progress.
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>
#include "ros2ebpf/exporter.h"

#define DEFAULT_TIMEOUT_MS 5000
#define DEFAULT_MAX_CONNECTIONS 64
#define MAX_LISTENERS 4
#define MAX_PENDING_INPUT (1024 * 1024)     /* a request_fn that never completes a request */
#define ACCEPT_RETRY_MS 1000                /* after an accept that failed for lack of resources */

enum { SRC_LISTENER = 1, SRC_CONN, SRC_TIMER };    /* what epoll data.ptr points to starts with */

struct listener {
    int kind;
    int fd;
    ros2ebpf_request_fn fn;
    void *ctx;
    int keep_idle;
    int64_t resume_ms;              /* out of the epoll set until then; 0 = in it */
};

struct conn {
    int kind;
    int fd;
    struct listener *l;
    struct ros2ebpf_buf in;         /* received, not yet a complete request */
    struct ros2ebpf_buf out;        /* response(s) not yet sent, from out_off */
    size_t out_off;
    int64_t active_ms;              /* last accept, receive or send */
    uint32_t events;                /* current epoll interest */
    int eof;                        /* the peer sent everything it will send */
    int closing;                    /* close once `out` is sent */
    int dead;                       /* closed in this batch; freed at its end */
    struct conn *next;
};

struct ros2ebpf_server {
    int ep;
    int tfd;
    int timer_kind;
    int timeout_ms;
    unsigned max_conns;
    struct listener listeners[MAX_LISTENERS];
    int n_listeners;
    struct conn *conns;
    struct conn *dead;
    int64_t armed_ms;               /* deadline the timerfd is set to; 0 = disarmed */
    struct ros2ebpf_server_stats stats;
};

static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int out_pending(const struct conn *c)
{
    return c->out_off < c->out.len;
}

/* A connection has a deadline while something is in flight: a request that is not complete, a
 * response that is not sent, or no request yet on a listener whose connections serve one. */
static int in_flight(const struct conn *c)
{
    return !c->l->keep_idle || c->in.len > 0 || out_pending(c);
}

static void conn_kill(struct ros2ebpf_server *s, struct conn *c)
{
    if (c->dead)
        return;
    close(c->fd);                   /* leaves the epoll set with it */
    c->fd = -1;
    c->dead = 1;
    for (struct conn **p = &s->conns; *p; p = &(*p)->next)
        if (*p == c) {
            *p = c->next;
            break;
        }
    c->next = s->dead;
    s->dead = c;
    s->stats.connections--;
}

static void reap(struct ros2ebpf_server *s)
{
    while (s->dead) {
        struct conn *c = s->dead;
        s->dead = c->next;
        ros2ebpf_buf_free(&c->in);
        ros2ebpf_buf_free(&c->out);
        free(c);
    }
}

static void conn_flush(struct ros2ebpf_server *s, struct conn *c)
{
    while (out_pending(c)) {
        ssize_t w = send(c->fd, c->out.data + c->out_off, c->out.len - c->out_off,
                         MSG_NOSIGNAL | MSG_DONTWAIT);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK)
                conn_kill(s, c);
            return;
        }
        c->out_off += (size_t)w;
        c->active_ms = now_ms();
    }
    ros2ebpf_buf_free(&c->out);     /* a response can be megabytes: not kept per connection */
    c->out_off = 0;
}

static void conn_interest(struct ros2ebpf_server *s, struct conn *c)
{
    /* While a response waits for the peer, no further request is read from it. */
    uint32_t want = out_pending(c) ? EPOLLOUT : EPOLLIN;
    if (want == c->events)
        return;
    struct epoll_event ev = { .events = want, .data.ptr = c };
    if (epoll_ctl(s->ep, c->events ? EPOLL_CTL_MOD : EPOLL_CTL_ADD, c->fd, &ev))
        conn_kill(s, c);
    else
        c->events = want;
}

/* Answer the complete requests in `in`, one at a time while the responses go out. */
static void conn_process(struct ros2ebpf_server *s, struct conn *c)
{
    while (!c->closing && !out_pending(c) && c->in.len > 0) {
        int close_after = 0;
        ssize_t used = c->l->fn(c->l->ctx, c->in.data, c->in.len, &c->out, &close_after);
        if (used < 0 || (size_t)used > c->in.len) {
            conn_kill(s, c);
            return;
        }
        if (used == 0)
            break;
        memmove(c->in.data, c->in.data + used, c->in.len - (size_t)used);
        c->in.len -= (size_t)used;
        c->in.data[c->in.len] = '\0';
        if (close_after)
            c->closing = 1;
        conn_flush(s, c);
        if (c->dead)
            return;
    }
    if (!out_pending(c) && (c->closing || c->eof)) {
        conn_kill(s, c);
        return;
    }
    if (c->in.len > MAX_PENDING_INPUT) {
        conn_kill(s, c);
        return;
    }
    conn_interest(s, c);
}

static void conn_readable(struct ros2ebpf_server *s, struct conn *c)
{
    char chunk[65536];
    ssize_t r = recv(c->fd, chunk, sizeof(chunk), MSG_DONTWAIT);
    if (r < 0) {
        if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
            conn_kill(s, c);
        return;
    }
    if (r == 0) {
        c->eof = 1;
    } else {
        if (ros2ebpf_buf_append(&c->in, chunk, (size_t)r)) {
            conn_kill(s, c);
            return;
        }
        c->active_ms = now_ms();
    }
    conn_process(s, c);
}

static void conn_event(struct ros2ebpf_server *s, struct conn *c, uint32_t events)
{
    if (c->dead)
        return;
    if (events & EPOLLIN) {
        conn_readable(s, c);        /* finds the end of the stream or the error by itself */
    } else if (events & (EPOLLERR | EPOLLHUP)) {
        conn_kill(s, c);
    } else if (events & EPOLLOUT) {
        conn_flush(s, c);
        if (!c->dead)
            conn_process(s, c);
    }
}

static struct conn *least_recently_active(struct ros2ebpf_server *s)
{
    struct conn *oldest = s->conns;
    for (struct conn *c = s->conns; c; c = c->next)     /* newest first: a tie goes to the older */
        if (c->active_ms <= oldest->active_ms)
            oldest = c;
    return oldest;
}

static void listener_pause(struct ros2ebpf_server *s, struct listener *l)
{
    epoll_ctl(s->ep, EPOLL_CTL_DEL, l->fd, NULL);
    l->resume_ms = now_ms() + ACCEPT_RETRY_MS;
}

static void listener_accept(struct ros2ebpf_server *s, struct listener *l)
{
    for (int i = 0; i < 16; i++) {
        int fd = accept4(l->fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0) {
            if (errno == EINTR || errno == ECONNABORTED)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return;
            /* No descriptor or memory for it: the pending connection stays in the backlog and
             * would wake the loop again at once. Make room with a connection of ours; without
             * one, or for any other error, leave the listener alone for a moment. */
            int room = errno == EMFILE || errno == ENFILE || errno == ENOBUFS || errno == ENOMEM;
            if (room && s->conns) {
                conn_kill(s, least_recently_active(s));
                s->stats.evicted++;
                continue;
            }
            listener_pause(s, l);
            return;
        }
        if (s->stats.connections >= s->max_conns) {
            conn_kill(s, least_recently_active(s));
            s->stats.evicted++;
        }
        struct conn *c = calloc(1, sizeof(*c));
        if (!c) {
            close(fd);
            return;
        }
        c->kind = SRC_CONN;
        c->fd = fd;
        c->l = l;
        c->active_ms = now_ms();
        c->next = s->conns;
        s->conns = c;
        s->stats.connections++;
        s->stats.accepted++;
        conn_interest(s, c);
    }
}

/* Close what stopped making progress, resume the listeners, set the timer to the next deadline. */
static void housekeeping(struct ros2ebpf_server *s)
{
    int64_t now = now_ms(), next = 0;
    for (struct conn *c = s->conns, *n; c; c = n) {
        n = c->next;
        if (!in_flight(c))
            continue;
        int64_t deadline = c->active_ms + s->timeout_ms;
        if (deadline <= now) {
            conn_kill(s, c);
            s->stats.timed_out++;
        } else if (!next || deadline < next) {
            next = deadline;
        }
    }
    for (int i = 0; i < s->n_listeners; i++) {
        struct listener *l = &s->listeners[i];
        if (!l->resume_ms)
            continue;
        if (l->resume_ms <= now) {
            struct epoll_event ev = { .events = EPOLLIN, .data.ptr = l };
            l->resume_ms = epoll_ctl(s->ep, EPOLL_CTL_ADD, l->fd, &ev) ? now + ACCEPT_RETRY_MS : 0;
        }
        if (l->resume_ms && (!next || l->resume_ms < next))
            next = l->resume_ms;
    }
    if (next == s->armed_ms)
        return;
    struct itimerspec its = { 0 };
    if (next) {
        its.it_value.tv_sec = next / 1000;
        its.it_value.tv_nsec = (next % 1000) * 1000000;
    }
    timerfd_settime(s->tfd, TFD_TIMER_ABSTIME, &its, NULL);
    s->armed_ms = next;
}

struct ros2ebpf_server *ros2ebpf_server_new(const struct ros2ebpf_server_opts *opts)
{
    struct ros2ebpf_server *s = calloc(1, sizeof(*s));
    if (!s)
        return NULL;
    s->timer_kind = SRC_TIMER;
    s->timeout_ms = opts && opts->timeout_ms > 0 ? opts->timeout_ms : DEFAULT_TIMEOUT_MS;
    s->max_conns = opts && opts->max_connections > 0 ? (unsigned)opts->max_connections
                                                     : DEFAULT_MAX_CONNECTIONS;
    s->ep = epoll_create1(EPOLL_CLOEXEC);
    s->tfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    struct epoll_event ev = { .events = EPOLLIN, .data.ptr = &s->timer_kind };
    if (s->ep < 0 || s->tfd < 0 || epoll_ctl(s->ep, EPOLL_CTL_ADD, s->tfd, &ev)) {
        ros2ebpf_server_free(s);
        return NULL;
    }
    return s;
}

void ros2ebpf_server_free(struct ros2ebpf_server *s)
{
    if (!s)
        return;
    while (s->conns) {
        struct conn *c = s->conns;
        conn_flush(s, c);           /* what the socket takes now, e.g. the reply to `stop` */
        conn_kill(s, c);
    }
    reap(s);
    if (s->tfd >= 0)
        close(s->tfd);
    if (s->ep >= 0)
        close(s->ep);
    free(s);
}

int ros2ebpf_server_add(struct ros2ebpf_server *s, int listen_fd, ros2ebpf_request_fn fn, void *ctx,
                        int keep_idle)
{
    if (listen_fd < 0 || !fn)
        return -EINVAL;
    if (s->n_listeners == MAX_LISTENERS)
        return -ENOSPC;
    struct listener *l = &s->listeners[s->n_listeners];
    *l = (struct listener){ .kind = SRC_LISTENER, .fd = listen_fd, .fn = fn, .ctx = ctx,
                            .keep_idle = keep_idle };
    struct epoll_event ev = { .events = EPOLLIN, .data.ptr = l };
    if (epoll_ctl(s->ep, EPOLL_CTL_ADD, listen_fd, &ev))
        return -errno;
    s->n_listeners++;
    return 0;
}

int ros2ebpf_server_fd(const struct ros2ebpf_server *s)
{
    return s->ep;
}

int ros2ebpf_server_poll(struct ros2ebpf_server *s, int timeout_ms)
{
    struct epoll_event evs[16];
    int n = epoll_wait(s->ep, evs, 16, timeout_ms);
    if (n < 0)
        return -errno;
    for (int i = 0; i < n; i++) {
        switch (*(int *)evs[i].data.ptr) {
        case SRC_LISTENER:
            listener_accept(s, evs[i].data.ptr);
            break;
        case SRC_CONN:
            conn_event(s, evs[i].data.ptr, evs[i].events);
            break;
        case SRC_TIMER: {
            uint64_t expired;
            if (read(s->tfd, &expired, sizeof(expired)) < 0)
                break;              /* the deadline was moved meanwhile */
            break;
        }
        }
    }
    housekeeping(s);
    reap(s);
    return n;
}

void ros2ebpf_server_get_stats(const struct ros2ebpf_server *s, struct ros2ebpf_server_stats *out)
{
    *out = s->stats;
}
