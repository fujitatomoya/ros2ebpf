# Metrics reference

All series are produced by the exporter library from the pinned BPF maps at scrape time.
The daemon never computes a rate; use `rate()` / `increase()` server-side.

## Labels

| Label | On | Source |
|---|---|---|
| `host` | every series | daemon (`host:` config, `ROS2EBPF_HOST`, or kernel hostname) |
| `robot` | every series | collector `external_labels` on `remote_write`; or daemon `robot:` fallback |
| `domain_id` | endpoint series, `ros2_process_info` | `ROS_DOMAIN_ID` of the process; `"unknown"` if `environ` unreadable |
| `comm` | endpoint series, `ros2_process_info`, `ros2_udp_rcvbuf_drop_total` | `/proc/<pid>/comm` (15 chars) |
| `topic` / `service` | endpoint series | name as seen by rmw (fully expanded, 127 chars max) |
| `side` | service and action series | `client` or `server` |
| `action` | action series | the action name: the name of the endpoint without `/_action/<…>` |
| `call` | `ros2_rmw_action_request_total`, `ros2_rmw_action_response_total` | the service of the action: `send_goal`, `cancel_goal` or `get_result` |
| `accepted` | `ros2_rmw_action_goal_total` | `true` or `false`: the `accepted` field of the send_goal response |
| `status` | `ros2_rmw_action_result_total` | `succeeded`, `canceled`, `aborted` or `unknown`: the `status` field of the get_result response |
| `rmw` | endpoint series only with `exporter.rmw_label: true`; always on `ros2_process_info` | `RMW_IMPLEMENTATION`, else the identifier read from the rmw handle |
| `pid`, `container`, `localhost_only` | `ros2_process_info` only | `/proc` |
| `le` | histogram buckets | `histogram_buckets_seconds`; `action_duration_buckets_seconds` for `ros2_rmw_action_goal_duration_seconds` |

Endpoints that share a label set are summed (two publishers of `/tf` in one process; two `talker` processes).

Series per label set: one for a counter, and for `ros2_rmw_publish_period_seconds` one per bound plus `+Inf`, `_sum` and `_count`, 34 with the default 31 bounds.
`ros2_rmw_action_goal_duration_seconds` has 19 with its default 16 bounds, per action, side and process.
A host with 500 publishers exports about 17 000 histogram series; where that is too much for the link or for the central Prometheus, shorten `histogram_buckets_seconds`, or drop the buckets at the collector and keep the mean (`_sum / _count`):

```alloy
// deploy/alloy/config.alloy: prometheus.scrape then forwards to prometheus.relabel.ros2ebpf.receiver
prometheus.relabel "ros2ebpf" {
  forward_to = [prometheus.remote_write.central.receiver]
  rule {
    source_labels = ["__name__"]
    regex         = "ros2_rmw_publish_period_seconds_bucket"
    action        = "drop"
  }
}
```

The heatmap and the p50 / p99 panels of the "ROS 2 host" dashboard need the buckets.
Join process facts with `... * on (host, comm, domain_id) group_left (pid, container) ros2_process_info` when needed.

## Endpoint metrics

| Metric | Type | Meaning |
|---|---|---|
| `ros2_rmw_publish_total` | counter | calls to `rmw_publish` / `rmw_publish_loaned_message` per publisher |
| `ros2_rmw_publish_period_seconds` | histogram | interval between consecutive publishes of one publisher (`_bucket`, `_sum`, `_count`) |
| `ros2_rmw_take_total` | counter | `rmw_take_with_info` returning `taken == true` per subscription |
| `ros2_rmw_take_seq_gap_total` | counter | gap events in `publication_sequence_number` (only topics in `probes.seq_gap`) |
| `ros2_rmw_take_seq_lost_total` | counter | messages skipped according to those gaps |
| `ros2_rmw_service_request_total{side}` | counter | `client`: `rmw_send_request`; `server`: taken `rmw_take_request` |
| `ros2_rmw_service_response_total{side}` | counter | `server`: `rmw_send_response`; `client`: taken `rmw_take_response` |
| `ros2_udp_rcvbuf_drop_total{port,comm}` | counter | datagrams dropped on receive because the socket queue was full; `comm` resolved from `/proc/net/udp` when the port belongs to a known ROS process |

Counters disappear with their endpoint (`rmw_destroy_*`) or process.
Pinned maps keep them across daemon restarts.

## Action metrics

rmw has no action: an action `/fibonacci` is three services (`send_goal`, `cancel_goal`, `get_result`) and two topics (`feedback`, `status`) under `/fibonacci/_action/`.
Their endpoints are in the series above under those names (`service="/fibonacci/_action/send_goal"`, `topic="/fibonacci/_action/feedback"`), like any other service or topic.
The series below are the same endpoints by action, plus what the probes read from the goal and result messages; `side="client"` is the action client, `side="server"` the action server.

| Metric | Type | Meaning |
|---|---|---|
| `ros2_rmw_action_request_total{action,call,side}` | counter | requests of the three services: `client`: `rmw_send_request`; `server`: taken `rmw_take_request` |
| `ros2_rmw_action_response_total{action,call,side}` | counter | their responses: `server`: `rmw_send_response`; `client`: taken `rmw_take_response` |
| `ros2_rmw_action_goal_total{action,side,accepted}` | counter | goals the server answered, accepted or rejected (`server`: response sent, `client`: response taken) |
| `ros2_rmw_action_result_total{action,side,status}` | counter | results by final status (`server`: sent, `client`: taken); `unknown`: the server no longer has the goal (result expired, or a goal it never had) |
| `ros2_rmw_action_goal_duration_seconds{action,side}` | histogram | time from the goal request to the result response of the same goal, for results with a final status: on the client from `rmw_send_request` of send_goal to the taken get_result response, on the server from the taken send_goal request to `rmw_send_response` of get_result |
| `ros2_rmw_action_feedback_total{action,side}` | counter | feedback messages: `server`: publishes; `client`: takes |
| `ros2_rmw_action_status_total{action,side}` | counter | goal status array messages (one per state change of a goal on the server): `server`: publishes; `client`: takes |

The duration covers what the client waits for: the goal request, the execution, and the delivery of the result.
It ends with the result response, so on the server a result that is requested after the goal has finished counts the time until that request, and a goal whose result nobody requests has no sample.
A goal is matched to its result by its goal id inside one process: the client that sends the goal must be the one that requests the result, and the daemon must be running when the goal starts (a goal already running when the daemon starts, or across a daemon restart, has no sample).
A result with status `unknown` has no sample either.

The "ROS 2 robot" dashboard has two panels on these series: results by status with rejected goals, and the p50 / p95 goal duration, both on the server side.

What the probes do not see:

- **Message sizes** (goal, result, feedback, and those of any topic or service): rmw gets the message as a typed struct and serializes it inside the vendor library, so no size passes through `librmw_implementation.so`.
  It would take a probe per RMW implementation, or a size reported by rmw itself ([design.md](design.md), section 11).
- **Dropped messages as a count per action**: a request or response that is lost shows as a difference between the two sides (cookbook below), feedback and status messages as sequence gaps when the topic is in `probes.seq_gap`, and datagrams dropped by the kernel as `ros2_udp_rcvbuf_drop_total` of the process.

## Robot-level data

| Metric | Type | Meaning |
|---|---|---|
| `ros2_topic_expected_hz{topic}` | gauge | from `expectations.yaml`; no `host` label (one host of the robot serves it) |
| `ros2_topic_expected_takers{topic}` | gauge | optional expected number of takers |

## Identity

| Metric | Type | Meaning |
|---|---|---|
| `ros2_process_info{comm,pid,domain_id,rmw,container,localhost_only}` | gauge = 1 | one per process with endpoints seen |
| `ros2ebpf_host_info{machine_id,distro,arch,kernel,shim_path,offset_table,exporter_mode}` | gauge = 1 | one per host |
| `ros2ebpf_build_info{version}` | gauge = 1 | |

## Daemon / exporter health

| Metric | Type | Meaning |
|---|---|---|
| `ros2ebpf_probes_attached` / `ros2ebpf_probes_configured` | gauge | BPF links attached vs. asked for by config; alert when different |
| `ros2ebpf_map_entries{map}` | gauge | `endpoints`, `processes`, `udp_drops` |
| `ros2ebpf_map_abi` | gauge | pinned map layout version |
| `ros2ebpf_name_read_failures_total` | counter | `topic_name` unreadable in the probe (offset mismatch) |
| `ros2ebpf_id_read_failures_total` | counter | `implementation_identifier` unreadable |
| `ros2ebpf_unknown_rmw_processes` | gauge | processes whose identifier does not start with `rmw_` (offset mismatch) |
| `ros2ebpf_events_dropped_total` | counter | ring buffer full: a pid may stay unresolved until the 30 s GC |
| `ros2ebpf_map_full_total` | counter | endpoint map full (65536 entries) |
| `ros2ebpf_environ_read_failures_total` | counter | processes with `domain_id="unknown"` |
| `ros2ebpf_identity_resolve_failures_total` | counter | processes gone before `/proc` could be read |
| `ros2ebpf_unresolved_endpoints` | gauge | endpoints skipped this scrape (identity pending) |
| `ros2ebpf_unnamed_endpoints` | gauge | endpoints skipped (name unreadable) |
| `ros2ebpf_snapshot_read_errors` | gauge | map lookups that failed during this scrape (entries deleted mid-walk) |
| `ros2ebpf_scrape_duration_seconds` | gauge | previous scrape |

## PromQL cookbook

```promql
# publish rate per topic on a robot
sum by (topic) (rate(ros2_rmw_publish_total{robot="amr-07"}[1m]))

# the same, split by host (where is /tf published from?)
sum by (host, topic) (rate(ros2_rmw_publish_total{robot="amr-07"}[1m]))

# ratio to expectation (alerts use 0.8)
sum by (robot, topic) (rate(ros2_rmw_publish_total[30s])) / on (robot, topic) group_left ros2_topic_expected_hz

# cross-host loss: takes vs publishes x expected takers
sum by (robot, topic) (rate(ros2_rmw_take_total[1m]))
  / on (robot, topic)
  (sum by (robot, topic) (rate(ros2_rmw_publish_total[1m])) * on (robot, topic) group_left ros2_topic_expected_takers)

# p99 inter-publish interval (jitter) of one publisher
histogram_quantile(0.99, sum by (le) (rate(ros2_rmw_publish_period_seconds_bucket{robot="amr-07",topic="/imu/data"}[5m])))
# (resolved only to the buckets around the period: 2, 5, 10, 25 % steps around 10 ms, 100 ms and 1 s,
#  ±2 % around the other default periods, see histogram_buckets_seconds in configuration.md;
#  outside them it is interpolated in a wide bucket. The default has no bound below 9.5 ms or above 5 s:
#  for a topic faster than about 105 Hz every interval is in the first bucket and the quantile is a
#  point between 0 and 9.5 ms whatever the rate, and slower than 5 s it is 5 s. Put bounds around
#  the period of such a topic, or use the mean below.)

# mean inter-publish interval, exact
rate(ros2_rmw_publish_period_seconds_sum[5m]) / rate(ros2_rmw_publish_period_seconds_count[5m])

# service latency proxy: requests sent vs responses taken on the client side
sum by (service) (rate(ros2_rmw_service_request_total{side="client"}[1m]))
  - sum by (service) (rate(ros2_rmw_service_response_total{side="client"}[1m]))

# goals per second sent to an action, as its clients see it and as the server sees it
sum by (action) (rate(ros2_rmw_action_request_total{robot="amr-07",call="send_goal",side="client"}[5m]))
sum by (action) (rate(ros2_rmw_action_request_total{robot="amr-07",call="send_goal",side="server"}[5m]))

# requests of an action that did not reach the server (or its responses the client): client side minus
# server side over the same window. Both sides on one host: a count. Across hosts: compare the rates,
# as for topics. A client that is destroyed takes its series with it, so use windows the clients outlive.
sum by (robot, domain_id, action, call) (increase(ros2_rmw_action_request_total{side="client"}[5m]))
  - sum by (robot, domain_id, action, call) (increase(ros2_rmw_action_request_total{side="server"}[5m]))

# requests still without a response on the client side (in flight, or lost): goals waiting for
# acceptance, results of goals still running
sum by (action, call) (ros2_rmw_action_request_total{side="client"} - ros2_rmw_action_response_total{side="client"})

# share of rejected goals, and of goals that ended aborted
sum by (action) (rate(ros2_rmw_action_goal_total{side="server",accepted="false"}[15m]))
  / sum by (action) (rate(ros2_rmw_action_goal_total{side="server"}[15m]))
sum by (action) (rate(ros2_rmw_action_result_total{side="server",status="aborted"}[15m]))
  / sum by (action) (rate(ros2_rmw_action_result_total{side="server",status!="unknown"}[15m]))

# time to complete a goal: mean (exact) and p95 (to the bounds of action_duration_buckets_seconds)
sum by (action) (rate(ros2_rmw_action_goal_duration_seconds_sum{side="client"}[15m]))
  / sum by (action) (rate(ros2_rmw_action_goal_duration_seconds_count{side="client"}[15m]))
histogram_quantile(0.95, sum by (action, le) (rate(ros2_rmw_action_goal_duration_seconds_bucket{side="client"}[15m])))

# what the transport adds to a goal: duration on the client minus duration on the server (mean)
sum by (action) (rate(ros2_rmw_action_goal_duration_seconds_sum{side="client"}[15m]))
  / sum by (action) (rate(ros2_rmw_action_goal_duration_seconds_count{side="client"}[15m]))
- sum by (action) (rate(ros2_rmw_action_goal_duration_seconds_sum{side="server"}[15m]))
  / sum by (action) (rate(ros2_rmw_action_goal_duration_seconds_count{side="server"}[15m]))

# feedback messages lost between the server and a client (needs probes.seq_gap for the topic, or `all`)
increase(ros2_rmw_take_seq_lost_total{topic=~".*/_action/feedback"}[5m])

# processes with endpoints but unknown domain (identity problem)
ros2_process_info{domain_id="unknown"}

# which offset table row (rolling/<arch>) each host uses
count by (arch, offset_table) (ros2ebpf_host_info)
```
