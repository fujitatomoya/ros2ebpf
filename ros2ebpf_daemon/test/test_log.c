// SPDX-License-Identifier: Apache-2.0
/*
 * The log sinks, without journald: a datagram socket of the test stands in for
 * /run/systemd/journal/socket and receives what the daemon would send to the journal
 * (native protocol), and stderr is a temporary file.
 */
#include <endian.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "log.h"

static int fails;
static int report_fd = STDOUT_FILENO;
#define CHECK(c) do { if (!(c)) { dprintf(report_fd, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

/* ---- the fake journal -------------------------------------------------------- */

struct record {
    int n;
    char key[16][40];
    char val[16][2100];
};

static int journal_bind(const char *path)
{
    struct sockaddr_un sa = { .sun_family = AF_UNIX };
    snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", path);
    unlink(path);
    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0 || bind(fd, (struct sockaddr *)&sa, sizeof(sa))) {
        perror("bind");
        exit(1);
    }
    return fd;
}

/* One datagram -> fields. Returns 1, 0 when nothing is queued, -1 for a malformed record. */
static int journal_recv(int fd, struct record *r)
{
    static char buf[8192];
    ssize_t len = recv(fd, buf, sizeof(buf), MSG_DONTWAIT);
    if (len < 0)
        return 0;
    memset(r, 0, sizeof(*r));
    const char *p = buf, *end = buf + len;
    while (p < end) {
        if (r->n >= 16)
            return -1;
        const char *nl = memchr(p, '\n', end - p);
        if (!nl)
            return -1;
        const char *eq = memchr(p, '=', nl - p);
        const char *k = p, *v;
        size_t klen, vlen;
        if (eq) {                       /* FIELD=value\n */
            klen = eq - k;
            v = eq + 1;
            vlen = nl - v;
        } else {                        /* FIELD\n<le64 length><value>\n */
            uint64_t le;
            klen = nl - k;
            if (nl + 1 + sizeof(le) > end)
                return -1;
            memcpy(&le, nl + 1, sizeof(le));
            vlen = le64toh(le);
            v = nl + 1 + sizeof(le);
            if (vlen > (size_t)(end - v) || v + vlen == end || v[vlen] != '\n')
                return -1;
        }
        if (klen >= sizeof(r->key[0]) || vlen >= sizeof(r->val[0]))
            return -1;
        memcpy(r->key[r->n], k, klen);
        memcpy(r->val[r->n], v, vlen);
        p = v + vlen + 1;
        r->n++;
    }
    return 1;
}

static const char *field(const struct record *r, const char *key)
{
    for (int i = 0; i < r->n; i++)
        if (!strcmp(r->key[i], key))
            return r->val[i];
    return NULL;
}

static int field_is(const struct record *r, const char *key, const char *val)
{
    const char *v = field(r, key);
    return v && !strcmp(v, val);
}

/* ---- stderr -------------------------------------------------------------------- */

static int err_fd = -1;

static void stderr_capture(void)
{
    FILE *f = tmpfile();
    if (!f) {
        perror("tmpfile");
        exit(1);
    }
    report_fd = dup(STDERR_FILENO);
    err_fd = fileno(f);
    dup2(err_fd, STDERR_FILENO);
}

/* What was written to stderr since the last call. */
static const char *stderr_take(void)
{
    static char buf[1 << 16];
    ssize_t n = pread(err_fd, buf, sizeof(buf) - 1, 0);
    buf[n > 0 ? n : 0] = '\0';
    ftruncate(err_fd, 0);
    lseek(err_fd, 0, SEEK_SET);
    return buf;
}

int main(void)
{
    static struct record r;
    char dir[] = "/tmp/ros2ebpf-test-log-XXXXXX", path[128], missing[128];
    if (!mkdtemp(dir)) {
        perror("mkdtemp");
        return 1;
    }
    snprintf(path, sizeof(path), "%s/socket", dir);
    snprintf(missing, sizeof(missing), "%s/missing", dir);
    unsetenv("JOURNAL_STREAM");
    stderr_capture();

    /* names */
    CHECK(log_sink_parse("auto") == LOG_SINK_AUTO && log_sink_parse("stderr") == LOG_SINK_STDERR);
    CHECK(log_sink_parse("Journal") == LOG_SINK_JOURNAL && log_sink_parse("both") == LOG_SINK_BOTH);
    CHECK(log_sink_parse("syslog") < 0 && log_sink_parse("") < 0 && log_sink_parse(NULL) < 0);
    CHECK(!strcmp(log_sink_name(LOG_SINK_BOTH), "both") && !strcmp(log_sink_name(LOG_SINK_AUTO), "auto"));
    CHECK(!strcmp(log_level_name(LOG_WARN), "warn") && !strcmp(log_level_name(LOG_DEBUG), "debug"));

    /* before any log_set_sink(): stderr, in the usual format */
    CHECK(log_targets() == LOG_TO_STDERR);
    CHECK(!strcmp(log_journal_socket(), LOG_JOURNAL_SOCKET));
    g_log_level = LOG_INFO;
    log_info("first %s", "line");
    log_debug("not shown");
    const char *e = stderr_take();
    int Y, M, D, h, m, s;
    char tag, text[64];
    CHECK(sscanf(e, "%4d-%2d-%2dT%2d:%2d:%2dZ %c %63[^\n]", &Y, &M, &D, &h, &m, &s, &tag, text) == 8);
    CHECK(tag == 'I' && !strcmp(text, "first line") && !strstr(e, "not shown"));

    /* journal only: one record per line, with the indexed fields */
    int jfd = journal_bind(path);
    log_set_journal_socket(path);
    log_set_fields("1.2.3", "main", "amr-07");
    CHECK(log_set_sink(LOG_SINK_JOURNAL) == LOG_TO_JOURNAL);
    CHECK(log_targets() == LOG_TO_JOURNAL && log_journal_error() == 0);
    int line = __LINE__ + 1;
    log_info("hello %d", 42);
    char linestr[16];
    snprintf(linestr, sizeof(linestr), "%d", line);
    CHECK(journal_recv(jfd, &r) == 1);
    CHECK(field_is(&r, "MESSAGE", "hello 42"));
    CHECK(field_is(&r, "PRIORITY", "6"));
    CHECK(field_is(&r, "SYSLOG_IDENTIFIER", "ros2ebpfd"));
    CHECK(field_is(&r, "SYSLOG_FACILITY", "3"));
    CHECK(field_is(&r, "CODE_FILE", "test_log.c"));      /* not the path of the build machine */
    CHECK(field_is(&r, "CODE_LINE", linestr));
    CHECK(field_is(&r, "CODE_FUNC", "main"));
    CHECK(field_is(&r, "ROS2EBPF_COMPONENT", "test_log"));
    CHECK(field_is(&r, "ROS2EBPF_VERSION", "1.2.3"));
    CHECK(field_is(&r, "ROS2EBPF_HOST", "main"));
    CHECK(field_is(&r, "ROS2EBPF_ROBOT", "amr-07"));
    CHECK(journal_recv(jfd, &r) == 0);
    CHECK(stderr_take()[0] == '\0');                     /* nothing on stderr */

    /* levels: filtered by g_log_level, mapped to syslog priorities */
    log_debug("filtered");
    CHECK(journal_recv(jfd, &r) == 0);
    g_log_level = LOG_DEBUG;
    log_error("e");
    CHECK(journal_recv(jfd, &r) == 1 && field_is(&r, "PRIORITY", "3") && field_is(&r, "MESSAGE", "e"));
    log_warn("w");
    CHECK(journal_recv(jfd, &r) == 1 && field_is(&r, "PRIORITY", "4"));
    log_debug("d");
    CHECK(journal_recv(jfd, &r) == 1 && field_is(&r, "PRIORITY", "7"));
    g_log_level = LOG_INFO;

    /* a message of several lines (a verifier log through libbpf), with its own component */
    LOGC(LOG_WARN, "libbpf", "libbpf: %s", "line 1\nline 2");
    CHECK(journal_recv(jfd, &r) == 1);
    CHECK(field_is(&r, "MESSAGE", "libbpf: line 1\nline 2"));
    CHECK(field_is(&r, "ROS2EBPF_COMPONENT", "libbpf") && field_is(&r, "PRIORITY", "4"));
    CHECK(field_is(&r, "SYSLOG_IDENTIFIER", "ros2ebpfd") && field_is(&r, "ROS2EBPF_HOST", "main"));

    /* a longer message than the buffer is cut, not split over records */
    static char big[5000];
    memset(big, 'x', sizeof(big) - 1);
    log_info("%s", big);
    CHECK(journal_recv(jfd, &r) == 1 && strlen(field(&r, "MESSAGE")) == 2047 && field_is(&r, "PRIORITY", "6"));

    /* empty fields are left out; a newline in a value cannot start another field */
    log_set_fields("1.2.3", "ho\nst", "");
    log_info("x");
    CHECK(journal_recv(jfd, &r) == 1 && field_is(&r, "ROS2EBPF_HOST", "ho_st"));
    CHECK(!field(&r, "ROS2EBPF_ROBOT") && r.n == 10);
    log_set_fields(NULL, NULL, NULL);
    log_info("x");
    CHECK(journal_recv(jfd, &r) == 1 && r.n == 8 && !field(&r, "ROS2EBPF_VERSION") && !field(&r, "ROS2EBPF_HOST"));
    log_set_fields("1.2.3", "main", "amr-07");

    /* both */
    CHECK(log_set_sink(LOG_SINK_BOTH) == (LOG_TO_STDERR | LOG_TO_JOURNAL));
    log_warn("twice");
    CHECK(journal_recv(jfd, &r) == 1 && field_is(&r, "MESSAGE", "twice"));
    CHECK(strstr(stderr_take(), "Z W twice\n"));

    /* stderr only: nothing reaches the journal */
    CHECK(log_set_sink(LOG_SINK_STDERR) == LOG_TO_STDERR);
    log_info("stderr only");
    CHECK(journal_recv(jfd, &r) == 0 && strstr(stderr_take(), "Z I stderr only\n"));

    /* auto: both when the socket is there; the journal alone when stderr is the journal already */
    CHECK(log_set_sink(LOG_SINK_AUTO) == (LOG_TO_STDERR | LOG_TO_JOURNAL));
    struct stat st;
    char stream[64];
    CHECK(fstat(STDERR_FILENO, &st) == 0);
    snprintf(stream, sizeof(stream), "%llu:%llu", (unsigned long long)st.st_dev, (unsigned long long)st.st_ino);
    setenv("JOURNAL_STREAM", stream, 1);
    CHECK(log_set_sink(LOG_SINK_AUTO) == LOG_TO_JOURNAL);
    CHECK(log_set_sink(LOG_SINK_BOTH) == (LOG_TO_STDERR | LOG_TO_JOURNAL));    /* asked for: kept */
    snprintf(stream, sizeof(stream), "%llu:%llu", (unsigned long long)st.st_dev, (unsigned long long)st.st_ino + 1);
    setenv("JOURNAL_STREAM", stream, 1);                                       /* of another stream */
    CHECK(log_set_sink(LOG_SINK_AUTO) == (LOG_TO_STDERR | LOG_TO_JOURNAL));
    setenv("JOURNAL_STREAM", "garbage", 1);
    CHECK(log_set_sink(LOG_SINK_AUTO) == (LOG_TO_STDERR | LOG_TO_JOURNAL));
    unsetenv("JOURNAL_STREAM");

    /* no journal socket: stderr whatever was asked, and the reason is kept */
    log_set_journal_socket(missing);
    CHECK(log_set_sink(LOG_SINK_AUTO) == LOG_TO_STDERR && log_journal_error() == -ENOENT);
    CHECK(log_set_sink(LOG_SINK_JOURNAL) == LOG_TO_STDERR && log_journal_error() == -ENOENT);
    CHECK(log_set_sink(LOG_SINK_BOTH) == LOG_TO_STDERR);
    log_info("fallback");
    CHECK(strstr(stderr_take(), "Z I fallback\n") && log_journal_dropped() == 0);
    CHECK(log_set_sink(LOG_SINK_STDERR) == LOG_TO_STDERR && log_journal_error() == 0);
    log_set_journal_socket(NULL);
    CHECK(!strcmp(log_journal_socket(), LOG_JOURNAL_SOCKET));
    log_set_journal_socket(path);

    /* the journal goes away while running: the lines go to stderr and are counted, and the
     * journal is used again once it is back */
    CHECK(log_set_sink(LOG_SINK_JOURNAL) == LOG_TO_JOURNAL);
    close(jfd);
    unlink(path);
    log_info("lost 1");
    log_info("lost 2");
    e = stderr_take();
    CHECK(strstr(e, "Z I lost 1\n") && strstr(e, "Z I lost 2\n") && log_journal_dropped() == 2);
    CHECK(log_targets() == LOG_TO_JOURNAL);
    jfd = journal_bind(path);
    struct timespec wait = { 1, 200000000 };
    nanosleep(&wait, NULL);                              /* one reconnect attempt a second */
    log_info("back");
    CHECK(journal_recv(jfd, &r) == 1 && field_is(&r, "MESSAGE", "back"));
    CHECK(stderr_take()[0] == '\0' && log_journal_dropped() == 2);

    /* a journal that does not read: the sender waits for it once, briefly, and then not at all */
    unsigned long long before = log_journal_dropped();
    struct timespec t0, t1;
    int sent = 0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    while (log_journal_dropped() < before + 1000 && sent < 200000) {
        log_info("flood %d", sent);
        sent++;
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double took = (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;
    CHECK(log_journal_dropped() == before + 1000);
    CHECK(took >= 0.09 && took < 1.0);                   /* one wait of 100 ms, not a thousand */
    char last[32];
    snprintf(last, sizeof(last), "Z I flood %d\n", sent - 1);
    CHECK(strstr(stderr_take(), last) != NULL);          /* what the journal did not take */
    int got = 0;
    while (journal_recv(jfd, &r) == 1)
        got++;
    CHECK(got == sent - 1000);
    log_info("after the flood");
    CHECK(journal_recv(jfd, &r) == 1 && field_is(&r, "MESSAGE", "after the flood"));

    /* a journal that reads, later than the records come (a burst at debug level): none is dropped.
     * The reader is another process; it starts after the queue is full. */
    nanosleep(&(struct timespec){ 2, 100000000 }, NULL); /* past the "do not wait" seconds */
    before = log_journal_dropped();
    enum { BURST = 5000 };
    pid_t reader = fork();
    if (reader == 0) {
        nanosleep(&(struct timespec){ 0, 30000000 }, NULL);
        struct timespec idle = { 0, 1000000 };
        int n = 0;
        for (int quiet = 0; n < BURST && quiet < 3000; ) {
            if (journal_recv(jfd, &r) == 1) {
                n++;
                quiet = 0;
            } else {
                nanosleep(&idle, NULL);
                quiet++;
            }
        }
        _exit(n == BURST ? 0 : 1);
    }
    for (int i = 0; i < BURST; i++)
        log_info("burst %d", i);
    int wstatus = -1;
    CHECK(waitpid(reader, &wstatus, 0) == reader && WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0);
    CHECK(log_journal_dropped() == before && stderr_take()[0] == '\0');

    /* errno of the caller survives a log line */
    errno = ENOSPC;
    log_info("errno");
    CHECK(errno == ENOSPC);

    close(jfd);
    unlink(path);
    rmdir(dir);
    if (fails)
        dprintf(report_fd, "%d check(s) failed\n", fails);
    else
        printf("test_log: all checks passed\n");
    return fails ? 1 : 0;
}
