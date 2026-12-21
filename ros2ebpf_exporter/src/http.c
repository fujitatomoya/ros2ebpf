// SPDX-License-Identifier: Apache-2.0
/* Minimal HTTP/1.1 responder: one request per connection, Connection: close. The connection itself
 * (accept, read, write, timeout) is server.c's: nothing here waits for the peer. */
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include "ros2ebpf/exporter.h"

int ros2ebpf_http_listen(const char *addr)
{
    char host[256] = "", port[16] = "";
    const char *colon;
    if (addr[0] == '[') {
        const char *end = strchr(addr, ']');
        if (!end || end[1] != ':')
            return -EINVAL;
        snprintf(host, sizeof(host), "%.*s", (int)(end - addr - 1), addr + 1);
        snprintf(port, sizeof(port), "%s", end + 2);
    } else if ((colon = strrchr(addr, ':')) != NULL) {
        snprintf(host, sizeof(host), "%.*s", (int)(colon - addr), addr);
        snprintf(port, sizeof(port), "%s", colon + 1);
    } else {
        snprintf(port, sizeof(port), "%s", addr);
    }

    struct addrinfo hints = { .ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM, .ai_flags = AI_PASSIVE };
    struct addrinfo *res = NULL;
    int gai = getaddrinfo(host[0] ? host : NULL, port, &hints, &res);
    if (gai != 0)
        return -EINVAL;
    int fd = -1, err = -EADDRNOTAVAIL;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype | SOCK_NONBLOCK | SOCK_CLOEXEC, ai->ai_protocol);
        if (fd < 0) {
            err = -errno;
            continue;
        }
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        if (bind(fd, ai->ai_addr, ai->ai_addrlen) == 0 && listen(fd, 16) == 0)
            break;
        err = -errno;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    return fd >= 0 ? fd : err;
}

static int respond(struct ros2ebpf_buf *out, int status, const char *reason, const char *ctype,
                   const char *body, size_t body_len)
{
    int rc = ros2ebpf_buf_printf(out,
                                 "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
                                 "Connection: close\r\n\r\n", status, reason, ctype, body_len);
    return rc ? rc : ros2ebpf_buf_append(out, body, body_len);
}

#define MAX_REQUEST 4096

ssize_t ros2ebpf_http_metrics_request(void *ctx, char *in, size_t len, struct ros2ebpf_buf *out,
                                      int *close_after)
{
    const struct ros2ebpf_http_metrics *m = ctx;
    int rc;
    *close_after = 1;
    if (!strstr(in, "\r\n\r\n") && !strstr(in, "\n\n")) {
        if (len < MAX_REQUEST)
            return 0;               /* the rest of the header is on its way */
        rc = respond(out, 431, "Request Header Fields Too Large", "text/plain",
                     "request too large\n", 18);
        return rc ? -1 : (ssize_t)len;
    }

    char method[8] = "", path[512] = "";
    sscanf(in, "%7s %511s", method, path);
    char *q = strchr(path, '?');
    if (q)
        *q = '\0';

    if (strcmp(method, "GET") != 0 && strcmp(method, "HEAD") != 0) {
        rc = respond(out, 405, "Method Not Allowed", "text/plain", "method not allowed\n", 19);
    } else if (strcmp(path, "/metrics") == 0) {
        struct ros2ebpf_buf body = { 0 };
        if (m->fn(m->ctx, &body))
            rc = respond(out, 503, "Service Unavailable", "text/plain", "maps unavailable\n", 17);
        else
            rc = respond(out, 200, "OK", "text/plain; version=0.0.4; charset=utf-8",
                         body.data ? body.data : "", body.len);
        ros2ebpf_buf_free(&body);
    } else if (strcmp(path, "/healthz") == 0) {
        rc = respond(out, 200, "OK", "text/plain", "ok\n", 3);
    } else if (strcmp(path, "/") == 0) {
        static const char body[] =
            "<html><head><title>ros2ebpf</title></head><body><h1>ros2ebpf</h1>"
            "<p><a href=\"/metrics\">/metrics</a></p></body></html>\n";
        rc = respond(out, 200, "OK", "text/html", body, sizeof(body) - 1);
    } else {
        rc = respond(out, 404, "Not Found", "text/plain", "not found\n", 10);
    }
    return rc ? -1 : (ssize_t)len;
}
