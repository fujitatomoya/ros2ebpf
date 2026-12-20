// SPDX-License-Identifier: Apache-2.0
/*
 * JSON-RPC 2.0 over a unix socket (and optionally HTTP). One request per
 * line, one response per line. The socket is group-accessible (0660, group
 * `ros2ebpf` when it exists) so `ros2 ebpf` can run unprivileged.
 *
 * Only the protocol is here: the connections are the exporter library's server.c, so a client
 * that keeps its connection open (`ros2 ebpf monitor`) does not hold the daemon's loop (#20).
 */
#include <errno.h>
#include <grp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include "control.h"
#include "log.h"
#include "ros2ebpf/exporter.h"

static int mkdir_parent(const char *path)
{
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "%s", path);
    char *slash = strrchr(tmp, '/');
    if (!slash || slash == tmp)
        return 0;
    *slash = '\0';
    if (mkdir(tmp, 0755) && errno != EEXIST)
        return -errno;
    return 0;
}

int control_init(struct control *c, const char *socket_path, const char *http_addr,
                 control_handler h, void *ctx)
{
    memset(c, 0, sizeof(*c));
    c->unix_fd = c->http_fd = -1;
    c->handler = h;
    c->ctx = ctx;
    snprintf(c->socket_path, sizeof(c->socket_path), "%s", socket_path);

    int rc = mkdir_parent(socket_path);
    if (rc) {
        log_error("control: cannot create directory for %s: %s", socket_path, strerror(-rc));
        return rc;
    }
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -errno;
    struct sockaddr_un sa = { .sun_family = AF_UNIX };
    snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", socket_path);
    unlink(socket_path);
    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) || listen(fd, 8)) {
        rc = -errno;
        close(fd);
        log_error("control: bind %s: %s", socket_path, strerror(-rc));
        return rc;
    }
    /* Who may talk to the daemon: the ros2ebpf group when it exists, otherwise the user who
     * started it through sudo (`ros2 ebpf start`), otherwise root only. */
    struct group *g = getgrnam("ros2ebpf");
    const char *sudo_uid = getenv("SUDO_UID"), *sudo_gid = getenv("SUDO_GID");
    char owner[64] = "";
    if (g) {
        chown(socket_path, (uid_t)-1, g->gr_gid);
        snprintf(owner, sizeof(owner), " (group ros2ebpf)");
    } else if (sudo_uid && sudo_gid) {
        chown(socket_path, (uid_t)atoi(sudo_uid), (gid_t)atoi(sudo_gid));
        snprintf(owner, sizeof(owner), " (owner uid %s, started through sudo)", sudo_uid);
    }
    chmod(socket_path, 0660);
    c->unix_fd = fd;
    log_info("control socket at %s%s", socket_path, owner);

    if (http_addr && http_addr[0]) {
        int hfd = ros2ebpf_http_listen(http_addr);
        if (hfd < 0) {
            log_error("control: http listen %s: %s", http_addr, strerror(-hfd));
            return hfd;
        }
        c->http_fd = hfd;
        log_info("control http at %s (no authentication: firewall it)", http_addr);
    }
    return 0;
}

void control_close(struct control *c)
{
    if (c->unix_fd >= 0) {
        close(c->unix_fd);
        unlink(c->socket_path);
    }
    if (c->http_fd >= 0)
        close(c->http_fd);
    c->unix_fd = c->http_fd = -1;
}

static struct json_object *error_response(struct json_object *id, int code, const char *msg)
{
    struct json_object *resp = json_object_new_object();
    json_object_object_add(resp, "jsonrpc", json_object_new_string("2.0"));
    json_object_object_add(resp, "id", id ? json_object_get(id) : NULL);
    struct json_object *err = json_object_new_object();
    json_object_object_add(err, "code", json_object_new_int(code));
    json_object_object_add(err, "message", json_object_new_string(msg));
    json_object_object_add(resp, "error", err);
    return resp;
}

struct json_object *control_dispatch(struct control *c, struct json_object *req)
{
    struct json_object *id = NULL, *method = NULL, *params = NULL;
    json_object_object_get_ex(req, "id", &id);
    if (!json_object_object_get_ex(req, "method", &method) || !json_object_is_type(method, json_type_string))
        return error_response(id, -32600, "invalid request: missing method");
    json_object_object_get_ex(req, "params", &params);

    struct json_object *result = NULL;
    char errmsg[256] = "";
    int rc = c->handler(c->ctx, json_object_get_string(method), params, &result, errmsg, sizeof(errmsg));
    if (rc)
        return error_response(id, rc, errmsg[0] ? errmsg : "error");
    struct json_object *resp = json_object_new_object();
    json_object_object_add(resp, "jsonrpc", json_object_new_string("2.0"));
    json_object_object_add(resp, "id", id ? json_object_get(id) : NULL);
    json_object_object_add(resp, "result", result ? result : json_object_new_object());
    return resp;
}

int control_attach(struct control *c, struct ros2ebpf_server *srv)
{
    int rc = ros2ebpf_server_add(srv, c->unix_fd, control_line_request, c, 1);
    if (!rc && c->http_fd >= 0)
        rc = ros2ebpf_server_add(srv, c->http_fd, control_http_request, c, 0);
    return rc;
}

static int answer_line(struct ros2ebpf_buf *out, struct json_object *resp)
{
    const char *text = json_object_to_json_string_ext(resp, JSON_C_TO_STRING_PLAIN);
    int rc = ros2ebpf_buf_append(out, text, strlen(text));
    if (!rc)
        rc = ros2ebpf_buf_append(out, "\n", 1);
    json_object_put(resp);
    return rc;
}

ssize_t control_line_request(void *ctx, char *in, size_t len, struct ros2ebpf_buf *out,
                             int *close_after)
{
    struct control *c = ctx;
    char *nl = memchr(in, '\n', len);
    if (!nl) {
        if (len < CONTROL_MAX_REQUEST)
            return 0;               /* the rest of the line is on its way */
        *close_after = 1;
        if (answer_line(out, error_response(NULL, -32600, "invalid request: line too long")))
            return -1;
        return (ssize_t)len;
    }
    *nl = '\0';
    if (*in) {
        struct json_object *req = json_tokener_parse(in);
        int rc = answer_line(out, req ? control_dispatch(c, req)
                                      : error_response(NULL, -32700, "parse error"));
        if (req)
            json_object_put(req);
        if (rc)
            return -1;
    }
    return nl - in + 1;
}

ssize_t control_http_request(void *ctx, char *in, size_t len, struct ros2ebpf_buf *out,
                             int *close_after)
{
    struct control *c = ctx;
    *close_after = 1;
    char *he = strstr(in, "\r\n\r\n");
    if (!he)
        return len < CONTROL_MAX_REQUEST ? 0 : -1;
    size_t header_end = (size_t)(he - in) + 4, content_length = 0;
    const char *cl = strcasestr(in, "content-length:");
    if (cl && cl < he)
        content_length = strtoul(cl + 15, NULL, 10);
    if (content_length > CONTROL_MAX_REQUEST)
        return -1;
    if (len < header_end + content_length)
        return 0;                   /* the rest of the body is on its way */
    char method[8] = "", path[256] = "";
    sscanf(in, "%7s %255s", method, path);

    struct json_object *resp = NULL;
    int status = 200;
    if (!strcmp(method, "POST") && !strcmp(path, "/rpc")) {
        struct json_object *r = json_tokener_parse(in + header_end);
        resp = r ? control_dispatch(c, r) : error_response(NULL, -32700, "parse error");
        if (r)
            json_object_put(r);
    } else if (!strcmp(method, "GET") && !strcmp(path, "/status")) {
        struct json_object *r = json_object_new_object();
        json_object_object_add(r, "method", json_object_new_string("status"));
        json_object_object_add(r, "id", json_object_new_int(1));
        resp = control_dispatch(c, r);
        json_object_put(r);
    } else {
        status = 404;
        resp = error_response(NULL, -32601, "use POST /rpc or GET /status");
    }
    const char *body = json_object_to_json_string_ext(resp, JSON_C_TO_STRING_PLAIN);
    int rc = ros2ebpf_buf_printf(out,
                                 "HTTP/1.1 %d %s\r\nContent-Type: application/json\r\n"
                                 "Content-Length: %zu\r\nConnection: close\r\n\r\n%s\n",
                                 status, status == 200 ? "OK" : "Not Found", strlen(body) + 1,
                                 body);
    json_object_put(resp);
    return rc ? -1 : (ssize_t)len;
}
