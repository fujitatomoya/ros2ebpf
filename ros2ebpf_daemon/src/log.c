// SPDX-License-Identifier: Apache-2.0
/*
 * Log sinks of ros2ebpfd: stderr and the systemd journal.
 *
 * The journal is written through its native protocol (https://systemd.io/JOURNAL_NATIVE_PROTOCOL):
 * one datagram per record on /run/systemd/journal/socket, made of `FIELD=value\n` lines, or
 * `FIELD\n<64-bit little-endian length><value>\n` for a value with a newline in it. No libsystemd:
 * the daemon image stays as it is, and a container reaches the journal of its host with the socket
 * directory bind-mounted. journald adds the trusted fields itself (_PID, _COMM, _EXE, _UID,
 * _HOSTNAME, _BOOT_ID, ...), stores, indexes and rotates.
 *
 * A record must not stall the daemon's loop. The datagram is sent without blocking; when journald
 * has not read the previous ones yet (a burst: the verifier log at debug level) it is waited for,
 * JOURNAL_WAIT_MS at most, and once that was not enough not again for the next second. A record the
 * journal does not take is written to stderr instead and counted.
 */
#include <endian.h>
#include <errno.h>
#include <poll.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include "log.h"

#define JOURNAL_WAIT_MS 100

int g_log_level = LOG_INFO;

static struct {
    int targets;                     /* LOG_TO_* in effect */
    int fd;                          /* datagram socket connected to the journal, or -1 */
    int journal_err;                 /* -errno of the last failed connect, 0 when connected */
    time_t retry_at;                 /* CLOCK_MONOTONIC second of the next reconnect attempt */
    time_t busy_until;               /* journald did not catch up: no waiting for it before this second */
    unsigned long long dropped;
    char path[sizeof(((struct sockaddr_un *)0)->sun_path)];
    char version[32], host[256], robot[64];
} L = { .targets = LOG_TO_STDERR, .fd = -1, .path = LOG_JOURNAL_SOCKET };

static const char *const sink_names[] = { "auto", "stderr", "journal", "both" };

int log_sink_parse(const char *s)
{
    for (int i = 0; s && i < (int)(sizeof(sink_names) / sizeof(sink_names[0])); i++)
        if (!strcasecmp(s, sink_names[i]))
            return i;
    return -1;
}

const char *log_sink_name(int sink)
{
    return sink >= 0 && sink < (int)(sizeof(sink_names) / sizeof(sink_names[0])) ? sink_names[sink] : "auto";
}

const char *log_level_name(int level)
{
    static const char *const names[] = { "error", "warn", "info", "debug" };
    return level >= LOG_ERROR && level <= LOG_DEBUG ? names[level] : "info";
}

/* A field value is one line: anything else in it would start another field. */
static void set_field(char *dst, size_t n, const char *v)
{
    snprintf(dst, n, "%s", v ? v : "");
    for (char *p = dst; *p; p++)
        if ((unsigned char)*p < 0x20 || *p == 0x7f)
            *p = '_';
}

void log_set_fields(const char *version, const char *host, const char *robot)
{
    set_field(L.version, sizeof(L.version), version);
    set_field(L.host, sizeof(L.host), host);
    set_field(L.robot, sizeof(L.robot), robot);
}

void log_set_journal_socket(const char *path)
{
    snprintf(L.path, sizeof(L.path), "%s", path && path[0] ? path : LOG_JOURNAL_SOCKET);
}

const char *log_journal_socket(void) { return L.path; }
unsigned long long log_journal_dropped(void) { return L.dropped; }
int log_targets(void) { return L.targets; }

static time_t mono_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec;
}

/* connect() on a datagram socket checks that someone is bound to the path: a stale socket file or a
 * missing bind mount fails here, not at the first record. */
static int journal_connect(void)
{
    struct sockaddr_un sa = { .sun_family = AF_UNIX };
    snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", L.path);
    if (L.fd >= 0)
        close(L.fd);
    L.fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (L.fd >= 0 && connect(L.fd, (struct sockaddr *)&sa, sizeof(sa))) {
        int e = errno;
        close(L.fd);
        L.fd = -1;
        errno = e;
    }
    L.journal_err = L.fd < 0 ? -errno : 0;
    L.retry_at = mono_now() + 1;
    return L.journal_err;
}

/* systemd sets JOURNAL_STREAM=<dev>:<ino> of the stream it connected to stdout / stderr of a unit. */
static int stderr_is_journal(void)
{
    const char *e = getenv("JOURNAL_STREAM");
    unsigned long long dev, ino;
    struct stat st;
    if (!e || sscanf(e, "%llu:%llu", &dev, &ino) != 2 || fstat(STDERR_FILENO, &st))
        return 0;
    return (unsigned long long)st.st_dev == dev && (unsigned long long)st.st_ino == ino;
}

int log_set_sink(int sink)
{
    int want;
    switch (sink) {
    case LOG_SINK_STDERR:  want = LOG_TO_STDERR; break;
    case LOG_SINK_JOURNAL: want = LOG_TO_JOURNAL; break;
    case LOG_SINK_BOTH:    want = LOG_TO_STDERR | LOG_TO_JOURNAL; break;
    default:               sink = LOG_SINK_AUTO; want = LOG_TO_STDERR | LOG_TO_JOURNAL; break;
    }
    if (!(want & LOG_TO_JOURNAL)) {
        if (L.fd >= 0)
            close(L.fd);
        L.fd = -1;
        L.journal_err = 0;
    } else if (journal_connect()) {
        want = LOG_TO_STDERR;
    } else if (sink == LOG_SINK_AUTO && stderr_is_journal()) {
        want = LOG_TO_JOURNAL;
    }
    L.targets = want;
    return want;
}

int log_journal_error(void) { return L.journal_err; }

static void stderr_line(int level, const char *msg)
{
    static const char tags[] = "EWID";
    struct timespec ts;
    struct tm tm;
    clock_gettime(CLOCK_REALTIME, &ts);
    gmtime_r(&ts.tv_sec, &tm);
    fprintf(stderr, "%04d-%02d-%02dT%02d:%02d:%02dZ %c %s\n", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
            tm.tm_hour, tm.tm_min, tm.tm_sec, tags[level >= LOG_ERROR && level <= LOG_DEBUG ? level : LOG_INFO],
            msg);
}

/* 0, or -1 with errno; EAGAIN when journald does not read fast enough. */
static int journal_sendmsg(const struct msghdr *mh)
{
    if (sendmsg(L.fd, mh, MSG_DONTWAIT | MSG_NOSIGNAL) >= 0)
        return 0;
    if (errno != EAGAIN && errno != EWOULDBLOCK)
        return -1;
    /* the queue of journald is full: the socket is writable again as soon as it has read */
    struct pollfd pfd = { .fd = L.fd, .events = POLLOUT };
    if (mono_now() < L.busy_until || poll(&pfd, 1, JOURNAL_WAIT_MS) <= 0) {
        L.busy_until = mono_now() + 2;
        errno = EAGAIN;
        return -1;
    }
    return sendmsg(L.fd, mh, MSG_DONTWAIT | MSG_NOSIGNAL) < 0 ? -1 : 0;
}

static int journal_send(int level, const char *component, const char *file, int line, const char *func,
                        const char *msg)
{
    static const int priority[] = { 3, 4, 6, 7 };       /* syslog err, warning, info, debug */
    if (L.fd < 0 && (mono_now() < L.retry_at || journal_connect()))
        return -1;

    const char *base = strrchr(file, '/');
    base = base ? base + 1 : file;
    char comp[33];
    if (!component) {
        snprintf(comp, sizeof(comp), "%s", base);
        char *dot = strrchr(comp, '.');
        if (dot)
            *dot = '\0';
        component = comp;
    }

    /* every value below is bounded: 1024 bytes hold the longest head */
    char head[1024];
    int n = snprintf(head, sizeof(head),
                     "PRIORITY=%d\nSYSLOG_IDENTIFIER=" LOG_IDENTIFIER "\nSYSLOG_FACILITY=3\n"
                     "CODE_FILE=%.64s\nCODE_LINE=%d\nCODE_FUNC=%.64s\nROS2EBPF_COMPONENT=%.32s\n",
                     priority[level >= LOG_ERROR && level <= LOG_DEBUG ? level : LOG_INFO],
                     base, line, func, component);
    if (L.version[0])
        n += snprintf(head + n, sizeof(head) - n, "ROS2EBPF_VERSION=%s\n", L.version);
    if (L.host[0])
        n += snprintf(head + n, sizeof(head) - n, "ROS2EBPF_HOST=%s\n", L.host);
    if (L.robot[0])
        n += snprintf(head + n, sizeof(head) - n, "ROS2EBPF_ROBOT=%s\n", L.robot);

    size_t len = strlen(msg);
    uint64_t le_len = htole64(len);
    struct iovec iov[5];
    int k = 0;
    if (memchr(msg, '\n', len)) {       /* several lines (a verifier log): the length-prefixed form */
        iov[k++] = (struct iovec){ "MESSAGE\n", 8 };
        iov[k++] = (struct iovec){ &le_len, sizeof(le_len) };
    } else {
        iov[k++] = (struct iovec){ "MESSAGE=", 8 };
    }
    iov[k++] = (struct iovec){ (void *)msg, len };
    iov[k++] = (struct iovec){ "\n", 1 };
    iov[k++] = (struct iovec){ head, (size_t)n };
    struct msghdr mh = { .msg_iov = iov, .msg_iovlen = k };

    if (journal_sendmsg(&mh) == 0)
        return 0;
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == ENOBUFS || errno == EMSGSIZE)
        return -1;                      /* journald is not reading: this record only */
    /* journald went away (ECONNREFUSED, ENOTCONN, ...): reach it again, once now, then once a second */
    if (journal_connect() || journal_sendmsg(&mh))
        return -1;
    return 0;
}

void log_write(int level, const char *component, const char *file, int line, const char *func,
               const char *fmt, ...)
{
    int saved_errno = errno;
    char msg[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    int to = L.targets;
    if ((to & LOG_TO_JOURNAL) && journal_send(level, component, file, line, func, msg)) {
        L.dropped++;
        to |= LOG_TO_STDERR;            /* not lost: stderr takes what the journal did not */
    }
    if (to & LOG_TO_STDERR)
        stderr_line(level, msg);
    errno = saved_errno;
}
