// SPDX-License-Identifier: Apache-2.0
/*
 * The connections of the daemon's loop (server.c), with one thread as in the daemon: the test is
 * the clients and runs the server between their steps. What #20 was: one client that stays
 * connected, says nothing or does not read must not keep the others waiting.
 */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include "ros2ebpf/exporter.h"

static int fails;
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); fails++; } } while (0)

#define TIMEOUT_MS 300      /* of the server under test: short, the test waits for it */
#define QUICK_MS 150        /* "at once": well under TIMEOUT_MS, well over a loaded CI machine */

static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* ---- the protocols under test ------------------------------------------------ */

static int requests;

/* A line protocol: "big N" answers N bytes and a newline, "bye" answers and closes, "drop" drops
 * the connection, anything else is echoed. */
static ssize_t line_request(void *ctx, char *in, size_t len, struct ros2ebpf_buf *out, int *close_after)
{
    (void)ctx;
    char *nl = memchr(in, '\n', len);
    if (!nl)
        return 0;
    *nl = '\0';
    requests++;
    if (!strncmp(in, "big ", 4)) {
        size_t n = strtoul(in + 4, NULL, 10);
        char *fill = malloc(n);
        memset(fill, 'x', n);
        ros2ebpf_buf_append(out, fill, n);
        free(fill);
    } else if (!strcmp(in, "drop")) {
        return -1;
    } else {
        if (!strcmp(in, "bye"))
            *close_after = 1;
        ros2ebpf_buf_append(out, in, strlen(in));
    }
    ros2ebpf_buf_append(out, "\n", 1);
    return nl - in + 1;
}

static int render_fails;

static int render(void *ctx, struct ros2ebpf_buf *out)
{
    (void)ctx;
    if (render_fails)
        return -EIO;
    return ros2ebpf_buf_printf(out, "ros2ebpf_test 1\n");
}

/* ---- a server with both listeners, and its clients -------------------------- */

struct fixture {
    struct ros2ebpf_server *srv;
    struct ros2ebpf_http_metrics http;
    int line_fd, http_fd;
    char dir[64];
    struct sockaddr_un line_addr;
    struct sockaddr_in http_addr;
};

static void fixture_open(struct fixture *f, int max_connections)
{
    memset(f, 0, sizeof(*f));
    snprintf(f->dir, sizeof(f->dir), "/tmp/ros2ebpf-test-server-XXXXXX");
    if (!mkdtemp(f->dir)) {
        perror("mkdtemp");
        exit(2);
    }
    f->line_addr.sun_family = AF_UNIX;
    snprintf(f->line_addr.sun_path, sizeof(f->line_addr.sun_path), "%s/line.sock", f->dir);
    f->line_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (bind(f->line_fd, (struct sockaddr *)&f->line_addr, sizeof(f->line_addr)) || listen(f->line_fd, 16)) {
        perror("bind");
        exit(2);
    }
    f->http_fd = ros2ebpf_http_listen("127.0.0.1:0");
    socklen_t al = sizeof(f->http_addr);
    if (f->http_fd < 0 || getsockname(f->http_fd, (struct sockaddr *)&f->http_addr, &al)) {
        fprintf(stderr, "http listen: %s\n", strerror(f->http_fd < 0 ? -f->http_fd : errno));
        exit(2);
    }
    struct ros2ebpf_server_opts opts = { .timeout_ms = TIMEOUT_MS, .max_connections = max_connections };
    f->srv = ros2ebpf_server_new(&opts);
    f->http = (struct ros2ebpf_http_metrics){ .fn = render };
    if (!f->srv || ros2ebpf_server_add(f->srv, f->line_fd, line_request, NULL, 1) ||
        ros2ebpf_server_add(f->srv, f->http_fd, ros2ebpf_http_metrics_request, &f->http, 0)) {
        fprintf(stderr, "server setup failed\n");
        exit(2);
    }
    requests = 0;
    render_fails = 0;
}

static void fixture_close(struct fixture *f)
{
    ros2ebpf_server_free(f->srv);
    close(f->line_fd);
    close(f->http_fd);
    unlink(f->line_addr.sun_path);
    rmdir(f->dir);
}

static struct ros2ebpf_server_stats stats(struct fixture *f)
{
    struct ros2ebpf_server_stats st;
    ros2ebpf_server_get_stats(f->srv, &st);
    return st;
}

/* Run the server for `ms`, as the daemon's loop would: wait for its descriptor, then poll it. */
static void run(struct fixture *f, int ms)
{
    int64_t end = now_ms() + ms;
    do {
        ros2ebpf_server_poll(f->srv, ms ? 5 : 0);
    } while (now_ms() < end);
}

static int line_client(struct fixture *f)
{
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (connect(fd, (struct sockaddr *)&f->line_addr, sizeof(f->line_addr))) {
        perror("connect unix");
        exit(2);
    }
    fcntl(fd, F_SETFL, O_NONBLOCK);
    run(f, 0);
    return fd;
}

static int http_client(struct fixture *f)
{
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (connect(fd, (struct sockaddr *)&f->http_addr, sizeof(f->http_addr))) {
        perror("connect tcp");
        exit(2);
    }
    fcntl(fd, F_SETFL, O_NONBLOCK);
    run(f, 0);
    return fd;
}

static void say(int fd, const char *text)
{
    size_t n = strlen(text);
    if (send(fd, text, n, MSG_NOSIGNAL) != (ssize_t)n)
        CHECK(!"send");
}

/* Read from `fd` while the server runs, until `want` bytes are there, the peer closes it, or
 * `ms` went by. Returns the bytes read (`buf` is NUL-terminated); *closed says the peer closed. */
static size_t hear(struct fixture *f, int fd, char *buf, size_t cap, size_t want, int ms, int *closed)
{
    size_t got = 0;
    int64_t end = now_ms() + ms;
    if (closed)
        *closed = 0;
    for (;;) {
        ros2ebpf_server_poll(f->srv, 1);
        ssize_t r = recv(fd, buf + got, cap - 1 - got, 0);
        if (r > 0) {
            got += (size_t)r;
        } else if (r == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
            if (closed)
                *closed = 1;
            break;
        }
        if (got >= want || got == cap - 1 || now_ms() >= end)
            break;
    }
    buf[got] = '\0';
    return got;
}

/* One line request and its answer; 1 when the answer is `expect` and came within QUICK_MS. */
static int ask(struct fixture *f, int fd, const char *line, const char *expect)
{
    char buf[256];
    int64_t t0 = now_ms();
    say(fd, line);
    hear(f, fd, buf, sizeof(buf), strlen(expect), 2000, NULL);
    return !strcmp(buf, expect) && now_ms() - t0 < QUICK_MS;
}

/* One scrape on a connection of its own; 1 when it is answered with `status` within QUICK_MS. */
static int scrape(struct fixture *f, const char *request, const char *status, const char *body)
{
    char buf[4096];
    int closed, fd = http_client(f);
    int64_t t0 = now_ms();
    say(fd, request);
    hear(f, fd, buf, sizeof(buf), sizeof(buf), 2000, &closed);
    close(fd);
    int ok = closed && !strncmp(buf, status, strlen(status)) && strstr(buf, body) &&
             now_ms() - t0 < QUICK_MS;
    if (!ok)
        fprintf(stderr, "scrape: closed=%d after %lld ms: %.80s\n", closed, (long long)(now_ms() - t0), buf);
    return ok;
}

#define GET_METRICS "GET /metrics HTTP/1.1\r\nHost: localhost\r\n\r\n"

/* ---- the tests ------------------------------------------------------------- */

/* #20: `ros2 ebpf monitor` keeps one control connection and asks every 2 s; the scrape of
 * Prometheus and a second control client are answered all the same. */
static void test_connected_client_does_not_hold_the_others(void)
{
    struct fixture f;
    fixture_open(&f, 0);
    int monitor = line_client(&f);
    CHECK(ask(&f, monitor, "status\n", "status\n"));
    CHECK(scrape(&f, GET_METRICS, "HTTP/1.1 200 OK", "ros2ebpf_test 1\n"));
    int other = line_client(&f);
    CHECK(ask(&f, other, "status\n", "status\n"));
    CHECK(ask(&f, monitor, "snapshot\n", "snapshot\n"));
    /* between two requests the connection stays, however long: it has nothing in flight */
    run(&f, 2 * TIMEOUT_MS);
    CHECK(stats(&f).connections == 2);
    CHECK(stats(&f).timed_out == 0);
    CHECK(ask(&f, monitor, "status\n", "status\n"));
    CHECK(scrape(&f, GET_METRICS, "HTTP/1.1 200 OK", "ros2ebpf_test 1\n"));
    close(monitor);
    close(other);
    run(&f, 20);
    CHECK(stats(&f).connections == 0);
    fixture_close(&f);
}

/* A connection that says nothing (a port scan, a half-open socket) is not waited for, and is
 * closed after the timeout; so is a request that stops in the middle. */
static void test_silent_connection(void)
{
    struct fixture f;
    fixture_open(&f, 0);
    char buf[64];
    int closed;
    int silent = http_client(&f);
    int half = http_client(&f);
    say(half, "GET /metr");
    int stuck = line_client(&f);
    say(stuck, "no newline");
    CHECK(scrape(&f, GET_METRICS, "HTTP/1.1 200 OK", "ros2ebpf_test 1\n"));
    CHECK(stats(&f).connections == 3);
    run(&f, TIMEOUT_MS + 100);
    CHECK(stats(&f).connections == 0);
    CHECK(stats(&f).timed_out == 3);
    CHECK(hear(&f, silent, buf, sizeof(buf), 1, 100, &closed) == 0 && closed);
    CHECK(hear(&f, half, buf, sizeof(buf), 1, 100, &closed) == 0 && closed);
    CHECK(hear(&f, stuck, buf, sizeof(buf), 1, 100, &closed) == 0 && closed);
    CHECK(requests == 0);
    close(silent);
    close(half);
    close(stuck);
    fixture_close(&f);
}

/* A request in several pieces, several requests in one piece. */
static void test_partial_and_pipelined_requests(void)
{
    struct fixture f;
    fixture_open(&f, 0);
    char buf[4096];
    int closed;
    int c = line_client(&f);
    say(c, "hel");
    run(&f, 20);
    CHECK(requests == 0);
    CHECK(ask(&f, c, "lo\n", "hello\n"));
    CHECK(ask(&f, c, "a\nb\n\nc\n", "a\nb\n\nc\n"));
    CHECK(requests == 5);

    int h = http_client(&f);
    say(h, "GET /metrics HTTP/1.1\r\nHost: loc");
    run(&f, 20);
    say(h, "alhost\r\n\r\n");
    hear(&f, h, buf, sizeof(buf), sizeof(buf), 1000, &closed);
    CHECK(closed && !strncmp(buf, "HTTP/1.1 200 OK", 15) && strstr(buf, "\r\n\r\nros2ebpf_test 1\n"));
    close(h);
    close(c);
    fixture_close(&f);
}

/* A client that does not read its response: the others are served meanwhile, the response is
 * complete when it reads after all, and the connection is closed when it never does. */
static void test_slow_reader(void)
{
    struct fixture f;
    fixture_open(&f, 0);
    enum { BIG = 8 * 1024 * 1024 };
    char *buf = malloc(BIG + 16);
    int closed;
    int slow = line_client(&f);
    say(slow, "big 8388608\nafter\n");
    run(&f, 20);
    CHECK(requests == 1);               /* the second request waits for the first response to go */
    CHECK(scrape(&f, GET_METRICS, "HTTP/1.1 200 OK", "ros2ebpf_test 1\n"));
    int other = line_client(&f);
    CHECK(ask(&f, other, "status\n", "status\n"));
    size_t got = hear(&f, slow, buf, BIG + 16, BIG + 7, 5000, &closed);
    CHECK(got == BIG + 7 && !closed);
    CHECK(buf[0] == 'x' && buf[BIG - 1] == 'x' && !strcmp(buf + BIG, "\nafter\n"));
    CHECK(requests == 3);
    CHECK(ask(&f, slow, "again\n", "again\n"));

    int never = line_client(&f);
    say(never, "big 8388608\n");
    run(&f, TIMEOUT_MS + 100);
    CHECK(stats(&f).timed_out == 1);
    CHECK(stats(&f).connections == 2);
    CHECK(ask(&f, other, "status\n", "status\n"));
    close(never);
    close(slow);
    close(other);
    free(buf);
    fixture_close(&f);
}

/* The response goes out before the connection is closed: by the protocol ("bye"), or by a client
 * that sent its request and shut down its side. A protocol error drops the connection. */
static void test_close(void)
{
    struct fixture f;
    fixture_open(&f, 0);
    char buf[64];
    int closed;
    int c = line_client(&f);
    say(c, "bye\nnever answered\n");
    CHECK(hear(&f, c, buf, sizeof(buf), sizeof(buf), 1000, &closed) == 4 && closed && !strcmp(buf, "bye\n"));
    close(c);
    CHECK(requests == 1);

    c = line_client(&f);
    say(c, "one\ntwo\n");
    shutdown(c, SHUT_WR);
    CHECK(hear(&f, c, buf, sizeof(buf), sizeof(buf), 1000, &closed) == 8 && closed && !strcmp(buf, "one\ntwo\n"));
    close(c);

    c = line_client(&f);
    say(c, "drop\n");
    CHECK(hear(&f, c, buf, sizeof(buf), sizeof(buf), 1000, &closed) == 0 && closed);
    close(c);

    /* a client that is gone before its answer: the request is still executed, nothing is stuck */
    int before = requests;
    c = line_client(&f);
    say(c, "reset\n");
    close(c);
    run(&f, 20);
    CHECK(requests == before + 1);
    CHECK(stats(&f).connections == 0);
    fixture_close(&f);
}

/* More connections than the limit: the least recently active one makes room. */
static void test_connection_limit(void)
{
    struct fixture f;
    fixture_open(&f, 4);
    char buf[64];
    int closed, c[5];
    for (int i = 0; i < 4; i++) {
        c[i] = line_client(&f);
        CHECK(ask(&f, c[i], "hi\n", "hi\n"));
        run(&f, 3);                     /* distinct times of last activity */
    }
    CHECK(ask(&f, c[0], "hi\n", "hi\n"));   /* now c[1] is the least recently active */
    run(&f, 3);
    c[4] = line_client(&f);
    CHECK(stats(&f).connections == 4);
    CHECK(stats(&f).evicted == 1);
    CHECK(hear(&f, c[1], buf, sizeof(buf), 1, 100, &closed) == 0 && closed);
    for (int i = 0; i < 5; i++) {
        if (i != 1)
            CHECK(ask(&f, c[i], "hi\n", "hi\n"));
        close(c[i]);
    }
    fixture_close(&f);
}

static void test_http_responses(void)
{
    struct fixture f;
    fixture_open(&f, 0);
    CHECK(scrape(&f, "GET /metrics?x=1 HTTP/1.0\n\n", "HTTP/1.1 200 OK", "ros2ebpf_test 1\n"));
    CHECK(scrape(&f, "GET /healthz HTTP/1.1\r\n\r\n", "HTTP/1.1 200 OK", "\r\n\r\nok\n"));
    CHECK(scrape(&f, "GET / HTTP/1.1\r\n\r\n", "HTTP/1.1 200 OK", "<a href=\"/metrics\">"));
    CHECK(scrape(&f, "GET /nothing HTTP/1.1\r\n\r\n", "HTTP/1.1 404 Not Found", "not found\n"));
    CHECK(scrape(&f, "POST /metrics HTTP/1.1\r\n\r\n", "HTTP/1.1 405 Method Not Allowed", "\r\n\r\n"));
    render_fails = 1;
    CHECK(scrape(&f, GET_METRICS, "HTTP/1.1 503 Service Unavailable", "maps unavailable\n"));
    render_fails = 0;
    char big[8192];
    memset(big, 'a', sizeof(big) - 1);
    big[sizeof(big) - 1] = '\0';
    memcpy(big, "GET /", 5);
    CHECK(scrape(&f, big, "HTTP/1.1 431 ", "request too large\n"));
    CHECK(stats(&f).connections == 0);
    CHECK(stats(&f).accepted == 7);
    fixture_close(&f);
}

int main(void)
{
    test_connected_client_does_not_hold_the_others();
    test_silent_connection();
    test_partial_and_pipelined_requests();
    test_slow_reader();
    test_close();
    test_connection_limit();
    test_http_responses();
    if (fails) {
        fprintf(stderr, "%d check(s) failed\n", fails);
        return 1;
    }
    printf("test_server: ok\n");
    return 0;
}
