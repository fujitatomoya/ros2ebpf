// SPDX-License-Identifier: Apache-2.0
/*
 * The control protocol without the daemon: the two request functions on bytes as a connection
 * delivers them (in pieces, several at once, too many), then the real control socket served by
 * the exporter library's server with a client that stays connected (#20).
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include "control.h"
#include "log.h"

static int fails;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

static int calls;

/* `status` answers {"n": <calls so far>}; anything else is an unknown method. */
static int handler(void *ctx, const char *method, struct json_object *params,
                   struct json_object **result, char *errmsg, size_t errlen)
{
    (void)ctx;
    (void)params;
    if (strcmp(method, "status")) {
        snprintf(errmsg, errlen, "unknown method '%s'", method);
        return -32601;
    }
    *result = json_object_new_object();
    json_object_object_add(*result, "n", json_object_new_int(++calls));
    return 0;
}

/* One call of a request function on a copy of `text`, as the server makes it. */
static ssize_t feed(ros2ebpf_request_fn fn, struct control *c, const char *text,
                    struct ros2ebpf_buf *out, int *close_after)
{
    size_t len = strlen(text);
    char *in = malloc(len + 1);
    memcpy(in, text, len + 1);
    *close_after = 0;
    ros2ebpf_buf_free(out);
    ssize_t used = fn(c, in, len, out, close_after);
    free(in);
    return used;
}

static void test_line_protocol(struct control *c)
{
    struct ros2ebpf_buf out = { 0 };
    int close_after;
    const char *req = "{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"status\"}\n";
    calls = 0;

    /* a line that is not complete yet: nothing consumed, nothing answered */
    CHECK(feed(control_line_request, c, "{\"jsonrpc\":\"2.0\",\"id\":7,", &out, &close_after) == 0);
    CHECK(out.len == 0 && calls == 0);

    CHECK(feed(control_line_request, c, req, &out, &close_after) == (ssize_t)strlen(req));
    CHECK(out.data && !strcmp(out.data, "{\"jsonrpc\":\"2.0\",\"id\":7,\"result\":{\"n\":1}}\n"));
    CHECK(!close_after);

    /* two requests received together: one per call, the connection stays */
    char two[256];
    snprintf(two, sizeof(two), "%s%s", req, req);
    CHECK(feed(control_line_request, c, two, &out, &close_after) == (ssize_t)strlen(req));
    CHECK(calls == 2 && !close_after);

    /* an empty line is skipped */
    CHECK(feed(control_line_request, c, "\n", &out, &close_after) == 1);
    CHECK(out.len == 0);

    CHECK(feed(control_line_request, c, "not json\n", &out, &close_after) == 9);
    CHECK(out.data && strstr(out.data, "\"code\":-32700") && !close_after);
    CHECK(feed(control_line_request, c, "{\"id\":1,\"method\":\"nope\"}\n", &out, &close_after) > 0);
    CHECK(out.data && strstr(out.data, "\"code\":-32601") && strstr(out.data, "\"id\":1"));
    CHECK(feed(control_line_request, c, "{\"id\":1}\n", &out, &close_after) > 0);
    CHECK(out.data && strstr(out.data, "\"code\":-32600"));

    /* a line that never ends: answered with an error, then the connection is closed */
    char *big = malloc(CONTROL_MAX_REQUEST + 1);
    memset(big, 'a', CONTROL_MAX_REQUEST);
    big[CONTROL_MAX_REQUEST] = '\0';
    CHECK(feed(control_line_request, c, big, &out, &close_after) == CONTROL_MAX_REQUEST);
    CHECK(out.data && strstr(out.data, "line too long") && close_after);
    big[CONTROL_MAX_REQUEST - 1] = '\0';
    CHECK(feed(control_line_request, c, big, &out, &close_after) == 0);
    free(big);
    ros2ebpf_buf_free(&out);
}

static void test_http_protocol(struct control *c)
{
    struct ros2ebpf_buf out = { 0 };
    int close_after;
    const char *body = "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"status\"}";
    char req[512];
    calls = 0;

    /* the header, then the body, arrive in pieces */
    CHECK(feed(control_http_request, c, "POST /rpc HTTP/1.1\r\nContent-Le", &out, &close_after) == 0);
    snprintf(req, sizeof(req), "POST /rpc HTTP/1.1\r\nContent-Length: %zu\r\n\r\n%.10s", strlen(body), body);
    CHECK(feed(control_http_request, c, req, &out, &close_after) == 0);
    CHECK(out.len == 0 && calls == 0);

    snprintf(req, sizeof(req), "POST /rpc HTTP/1.1\r\ncontent-length: %zu\r\n\r\n%s", strlen(body), body);
    CHECK(feed(control_http_request, c, req, &out, &close_after) == (ssize_t)strlen(req));
    CHECK(close_after && calls == 1);
    CHECK(out.data && !strncmp(out.data, "HTTP/1.1 200 OK\r\n", 17));
    CHECK(out.data && strstr(out.data, "Content-Length: 42\r\n"));
    CHECK(out.data && strstr(out.data, "\r\n\r\n{\"jsonrpc\":\"2.0\",\"id\":3,\"result\":{\"n\":1}}\n"));

    CHECK(feed(control_http_request, c, "GET /status HTTP/1.1\r\nHost: x\r\n\r\n", &out, &close_after) > 0);
    CHECK(out.data && !strncmp(out.data, "HTTP/1.1 200 OK\r\n", 17) && strstr(out.data, "\"n\":2"));

    CHECK(feed(control_http_request, c, "GET /metrics HTTP/1.1\r\n\r\n", &out, &close_after) > 0);
    CHECK(out.data && !strncmp(out.data, "HTTP/1.1 404 Not Found\r\n", 24) && close_after);

    CHECK(feed(control_http_request, c, "POST /rpc HTTP/1.1\r\nContent-Length: 4\r\n\r\nnope", &out, &close_after) > 0);
    CHECK(out.data && strstr(out.data, "\"code\":-32700"));

    /* a body larger than a request may be: the connection is dropped */
    CHECK(feed(control_http_request, c, "POST /rpc HTTP/1.1\r\nContent-Length: 9999999\r\n\r\n{", &out,
               &close_after) < 0);
    ros2ebpf_buf_free(&out);
}

/* ---- the control socket, served ---------------------------------------------- */

static int client(const char *path)
{
    struct sockaddr_un sa = { .sun_family = AF_UNIX };
    snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", path);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa))) {
        perror("connect");
        exit(2);
    }
    fcntl(fd, F_SETFL, O_NONBLOCK);
    return fd;
}

/* Send `status` and read the answer line while the server runs; the `n` of the answer, or -1. */
static int call_status(struct ros2ebpf_server *srv, int fd)
{
    static const char req[] = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"status\"}\n";
    char buf[256];
    size_t got = 0;
    if (send(fd, req, sizeof(req) - 1, MSG_NOSIGNAL) != (ssize_t)(sizeof(req) - 1))
        return -1;
    struct timespec t0, t;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (;;) {
        ros2ebpf_server_poll(srv, 1);
        ssize_t r = recv(fd, buf + got, sizeof(buf) - 1 - got, 0);
        if (r > 0)
            got += (size_t)r;
        else if (r == 0)
            return -1;
        buf[got] = '\0';
        if (strchr(buf, '\n'))
            break;
        clock_gettime(CLOCK_MONOTONIC, &t);
        if (t.tv_sec - t0.tv_sec >= 2)
            return -1;              /* the daemon of #20: no answer while another client is connected */
    }
    const char *n = strstr(buf, "\"n\":");
    return n ? atoi(n + 4) : -1;
}

static void test_socket_with_a_client_that_stays(void)
{
    char dir[] = "/tmp/ros2ebpf-test-control-XXXXXX", path[128];
    if (!mkdtemp(dir)) {
        perror("mkdtemp");
        exit(2);
    }
    snprintf(path, sizeof(path), "%s/run/control.sock", dir);
    struct control ctl;
    CHECK(control_init(&ctl, path, "", handler, NULL) == 0);
    struct ros2ebpf_server *srv = ros2ebpf_server_new(NULL);
    CHECK(srv && control_attach(&ctl, srv) == 0);
    calls = 0;

    int monitor = client(path);         /* `ros2 ebpf monitor`: one connection, a request now and then */
    CHECK(call_status(srv, monitor) == 1);
    int once = client(path);            /* `ros2 ebpf status` meanwhile */
    CHECK(call_status(srv, once) == 2);
    close(once);
    CHECK(call_status(srv, monitor) == 3);
    int other = client(path);
    CHECK(call_status(srv, other) == 4);
    CHECK(call_status(srv, monitor) == 5);
    close(other);
    close(monitor);

    ros2ebpf_server_free(srv);
    control_close(&ctl);
    snprintf(path, sizeof(path), "%s/run", dir);
    rmdir(path);
    rmdir(dir);
}

int main(void)
{
    g_log_level = LOG_ERROR;
    struct control c = { .unix_fd = -1, .http_fd = -1, .handler = handler };
    test_line_protocol(&c);
    test_http_protocol(&c);
    test_socket_with_a_client_that_stays();
    if (fails) {
        fprintf(stderr, "%d check(s) failed\n", fails);
        return 1;
    }
    printf("test_control: ok\n");
    return 0;
}
