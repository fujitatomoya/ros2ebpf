/* SPDX-License-Identifier: Apache-2.0 */
#ifndef ROS2EBPF_CONTROL_H
#define ROS2EBPF_CONTROL_H
#include <stddef.h>
#include <sys/types.h>
#include <json-c/json.h>
#include "ros2ebpf/exporter.h"

#define CONTROL_MAX_REQUEST 65535      /* bytes of one request: a line, or the header and body */

/* Returns 0 and sets *result (owned by caller), or a JSON-RPC error code
 * (-32601 unknown method, -32602 bad params, -32000 server error) with errmsg. */
typedef int (*control_handler)(void *ctx, const char *method, struct json_object *params,
                               struct json_object **result, char *errmsg, size_t errlen);

struct control {
    int unix_fd;
    int http_fd;
    char socket_path[256];
    control_handler handler;
    void *ctx;
};

int  control_init(struct control *c, const char *socket_path, const char *http_addr,
                  control_handler h, void *ctx);
void control_close(struct control *c);
/* Has `srv` serve the control listeners: nothing in here waits for a client (#20). The unix
 * connections may stay open between requests (`ros2 ebpf monitor`, `ros2ebpf-ctl rpc`). */
int  control_attach(struct control *c, struct ros2ebpf_server *srv);
/* ros2ebpf_request_fn of the listeners; `ctx` is the struct control.
 * Newline-delimited JSON-RPC: one request per line, one response line each. */
ssize_t control_line_request(void *ctx, char *in, size_t len, struct ros2ebpf_buf *out,
                             int *close_after);
/* POST /rpc (JSON-RPC body) or GET /status, one request per connection. */
ssize_t control_http_request(void *ctx, char *in, size_t len, struct ros2ebpf_buf *out,
                             int *close_after);
/* Dispatch one request object; returns a response object (caller frees). */
struct json_object *control_dispatch(struct control *c, struct json_object *req);

#endif
