# Testing

## 1. Unit tests (no privileges, no BPF)

| Test | What it covers | Run |
|---|---|---|
| `ros2ebpf_exporter/test/test_render.c` | rendering from an in-memory snapshot: aggregation by label set, exclusion tombstones, unresolved/unnamed endpoints, escaping, cumulative histogram with `+Inf`/`_sum`/`_count`, service sides, UDP attribution, expectations, process/host info, self-health, `robot`/`rmw` labels, `expectations.yaml` parser; actions: the `action` label from the five `_action` names, client and server sides, goals by `accepted`, results by `status` (zero series included), goal-duration histogram on its own bounds, feedback and status topics, raw service and topic series kept, a name that only looks like an action | `colcon test --packages-select ros2ebpf_exporter` |
| `ros2ebpf_exporter/test/test_server.c` | the connections of the daemon's loop, with one thread as in the daemon (#20): a client that stays connected between its requests while scrapes and other clients are answered, a connection that says nothing and a request that stops in the middle (not waited for, closed after the timeout), requests in pieces and several at once, a client that does not read an 8 MiB response (the others are served, the response is complete when it reads, the connection is closed when it never does), close after the response, the connection limit, the HTTP responses (`/metrics`, `/healthz`, 404, 405, 431, 503) | same |
| `ros2ebpf_daemon/test/test_config.c` | full `config.yaml` parse, defaults, `seq_gap: all`, empty lists clearing defaults, invalid values, immutable-key diff, `action_duration_buckets_seconds`, the `topic_statistics` section (defaults, every key, values that are refused), offset table lookup (four offsets), distro-from-path, ELF symbol check | `colcon test --packages-select ros2ebpf_daemon` |
| `ros2ebpf_daemon/test/test_log.c` | the log sinks against a datagram socket standing in for journald: the fields of a record, level to `PRIORITY`, a message of several lines, `log_sink` resolution (`auto` with and without a socket, `$JOURNAL_STREAM`, fallback to stderr), a journal that goes away and comes back, a journal that does not read (one bounded wait, lines kept on stderr and counted), a burst that journald reads late (nothing dropped) | same |
| `ros2ebpf_daemon/test/test_control.c` | the control protocol on bytes as a connection delivers them: a line or an HTTP request in pieces, two requests at once, parse / method / request errors, a line or a body over the size limit; the real control socket with a client that stays connected while others come and go (#20) | same |
| `ros2ebpf/test/test_api.py` | unix-socket JSON-RPC client against a fake daemon, transports from host specs, `fleet.yaml`, target resolution, table formatting, rate computation (aggregation, filters, tombstones) | `colcon test --packages-select ros2ebpf` (or `cd ros2ebpf && pytest`) |
| `ros2ebpf/test/test_verbs.py` | config get/set on a file, value coercion, status table, ELF parser on libc and (if present) a real shim | same |
| `ros2ebpf/test/test_monitor.py` | the `ros2 ebpf monitor` view model: rates and sparkline history, processes and health views, filter and sort, styles (gaps highlighted, idle dimmed, unhealthy red), `--once` output | same |
| `ros2ebpf/test/test_daemon.py` | `ros2 ebpf start` / `stop`: command line (sudo or not), log file and journal in the summary, spawn detached, wait for the socket, stop through the `stop` RPC, failure paths (exit before answering, timeout, missing binary / config), against a fake `ros2ebpfd` executable; the topic statistics publisher: not started by default, started with the daemon and next to a running one, stopped with it, a publisher that does not start | same |
| `ros2ebpf/test/test_topic_statistics.py` | the topic statistics node without ROS: settings from the daemon's `config`, the statistics of a window from two snapshots (count and mean interval, a new endpoint, a reset, aggregation by `source_name`, domain, topic list, excluded topics), pacing of the messages, one publisher per daemon, the command that starts it, `config` keys and the `status -v` line | same |

`colcon test --merge-install && colcon test-result --verbose` in the workspace (the C tests go through `ament_add_test`).
The whole CI script, including the end-to-end test below, runs locally in the development container ([development.md](development.md), Build).

## 2. End-to-end (CI, every commit)

`end_to_end` in `scripts/github_workflows.sh`, in every job of `.github/workflows/ci.yaml` that runs the script: once per supported distribution (privileged container in the host pid namespace, so the BPF programs load on the runner kernel and the daemon can resolve the pids they report).
For Rolling everything is built from mainline source first (section 1), in `tomoyafujita/ros2dev:rolling`; for Jazzy and Lyrical the shim and the demo nodes are the released binaries under `/opt/ros/<distro>`, in `ros:<distro>-ros-base`.
The scenario and the assertions are the same; "mainline" below reads "the distribution's" there, and the offset table is `<distro>/<arch>`.

Scenario: the daemon with a static shim on the mainline-built `librmw_implementation.so` (`offset table rolling/<arch>`); the mainline `demo_nodes_cpp` `talker`, `listener`, `add_two_ints_server` and a client every second in domain 5, in the same container; the mainline `action_tutorials_cpp` `fibonacci_action_server` (rclcpp, the C++ message structs) and an rclpy client (the C ones) that sends a goal of order 3, one the server rejects (order 50), then a goal every few seconds.
Assertions on `ros2ebpf-ctl metrics`:

- publish / take counters for `/chatter` with `host`, `domain_id=5`, `comm`, growing over 3 s;
- service request and response counters on the server side;
- actions on `/fibonacci`: `send_goal` and `get_result` requests on both sides, a goal accepted, exactly one rejected (client and server), a result `succeeded` on both sides and none `aborted`, feedback published and taken, the raw `/fibonacci/_action/send_goal` service series still there, and a mean goal duration between 1.5 and 4 s on both sides (the server sleeps 1 s per step);
- publish-period histogram populated;
- `/rosout` excluded by default;
- `ros2_process_info` carries the pid, an `rmw_*` implementation and the domain;
- the daemon is started with `ros2 ebpf start` and stopped with `ros2 ebpf stop` (mainline ros2cli);
- `ros2 ebpf monitor --once` shows the talker and listener rows and the health line, and the curses UI renders `/chatter` for a few seconds under a pseudo-terminal;
- while a client keeps its control connection and asks every second, and a TCP connection on the metrics port says nothing, `/metrics` over HTTP and a second control client are answered at once (#20); `monitor --once --interval 6` gets both of its answers on one connection;
- `ros2ebpf_host_info{offset_table="rolling/…"}`;
- `probes_attached == probes_configured`, zero name read failures;
- short-lived client processes are swept (bounded number of process series);
- `disable take` turns the family off and `status -q` stays 0; `enable take` re-attaches 2/2 links;
- counters survive `ros2 ebpf stop` + `ros2 ebpf start` (pinned maps);
- `ros2 ebpf status` and `ros2 ebpf top --once` (mainline ros2cli) against the daemon, and `ros2 ebpf doctor` reporting the pid namespace of the daemon;
- changed `histogram_buckets_seconds`: histograms restart from zero on reload and on restart, the publish counter goes on; a reload without a change keeps them; the goal-duration histogram follows `action_duration_buckets_seconds` only (kept when the publish bounds change, restarted when its own do);
- `ros2ebpf-exporter --once` reads the daemon's maps, and refuses a map of another size or ABI.

`journal_sink`, the next step of the script, checks the daemon log with the default `log_sink: auto` (#19).
The CI container has no journald, so a datagram socket at `/run/systemd/journal/socket` stands in for it and keeps every record it receives:

- `ros2 ebpf start` and `ros2 ebpf status -v` say that the log is on stderr and in the journal;
- the records carry `SYSLOG_IDENTIFIER=ros2ebpfd`, `PRIORITY`, `CODE_*` and the `ROS2EBPF_*` fields, one record per line that is on stderr;
- `log_sink: journal` on reload: stderr gets nothing more;
- the journal goes away: the next lines are on stderr and `journal_dropped` counts them.

Where `/run/systemd/journal` is the one of the host (the development container of the README demo), the records go to the real journal and only the first item is checked.

`topic_statistics` checks the opt-in topic statistics (#31) with the 1 Hz talker and a listener in domain 5 and a second talker in domain 6:

- off by default: `ros2 ebpf start` starts no publisher and the node refuses to run by hand;
- enabled by `reload`: `ros2 ebpf start` starts the publisher next to the running daemon, `status -v` shows it, a second start and a second node leave the one publisher;
- a subscription of `/statistics` gets one `statistics_msgs/msg/MetricsMessage` per window for the talker (`publish_period`) and for the listener (`message_period`), and for nothing else (not the other domain, not `/rosout`, not `/statistics` itself): unit `ms`, the five data points in rclcpp's order, a mean of about 1000 ms, consecutive windows of 2 s;
- `enabled: false` on reload ends the publisher, and `ros2 ebpf stop` ends it with the daemon.

`pid_namespaces`, the last step of the script, runs nodes in another pid namespace than the daemon's (made with `unshare`, one domain per node):

- daemon in the container's namespace, talker and listener in a child namespace (a container seen from its host): both counted, `ros2_process_info` has the daemon's number of the pid, and the exit is swept;
- daemon in a nested namespace (a WSL2 distro, a kind node): a talker in the same namespace and one in a child of it are counted, one outside is not, and no pid stays unresolved.

Last verified run (kernel 7.0 host, ros2dev:rolling container, mainline source), `end_to_end`, `journal_sink`, `topic_statistics` and `pid_namespaces`; the same checks pass on the Jazzy binaries (Ubuntu 24.04, clang 18, libbpf 1.3) and on the Lyrical binaries, with `offset table jazzy/x86_64` and `lyrical/x86_64`:

```
PASS talker publishes /chatter in domain 5
PASS listener takes /chatter
PASS service requests on the server side
PASS service responses on the server side
PASS publish period histogram has samples
PASS /rosout excluded
PASS process identity
PASS host info with the rolling offset table
PASS no name read failures
PASS action: goal requests on the server side
PASS action: goal requests on the client side
PASS action: goal accepted (server)
PASS action: goal rejected once (server)
PASS action: goal rejected once (client)
PASS action: result succeeded (server)
PASS action: result succeeded (client)
PASS action: no aborted result
PASS action: feedback published by the server
PASS action: feedback taken by the client
PASS action: endpoints stay in the service series
PASS action: goal duration on the server side (10.00362 s over 5 goals)
PASS action: goal duration on the client side (10.0091324 s over 5 goals)
PASS counter grows (11 -> 14)
PASS exited processes are swept (5 process series)
PASS disable take -> family off
PASS status stays healthy (family no longer requested)
PASS enable take -> 2/2 links
PASS counters survived daemon restart (14 -> 18)
PASS reset: counters restarted from zero (18 -> 2)
PASS process identity resolved again after reset
PASS status healthy after reset
PASS doctor reports the pid namespace of the daemon
PASS curses monitor under a pty: endpoints, processes and health views, quit with q
PASS reload without a change keeps the histogram (25 -> 25)
PASS reload with other bounds restarts the histogram (25 -> 0), counter goes on (26 -> 26)
PASS reload with other publish bounds keeps the goal duration histogram (13 -> 13)
PASS reload with other action bounds restarts the goal duration histogram (13 -> 0)
PASS action: goal duration with the new bounds
PASS restart with other bounds restarts the histogram (8 -> 0), counter goes on (34 -> 34)
PASS external exporter reads the maps
PASS exporter refuses a map of another size
PASS exporter refuses a map of another ABI
e2e: all checks passed
PASS journal: 'ros2 ebpf start' says where the log is
PASS journal: status: stderr and journal with log_sink auto
PASS journal: 'ros2 ebpf status -v' shows the log line
PASS journal: records carry SYSLOG_IDENTIFIER, PRIORITY, CODE_* and ROS2EBPF_* fields
PASS journal: the same 16 lines are on stderr
PASS journal: log_sink journal: the journal alone after a reload
PASS journal: without the journal the lines go to stderr and are counted (1)
journal: all checks passed
PASS topic statistics: off by default: 'ros2 ebpf start' starts no publisher
PASS topic statistics: 'ros2 ebpf status -v' says off
PASS topic statistics: the node refuses to run without the opt-in
PASS topic statistics: enabled by a reload, no publisher yet
PASS topic statistics: 'ros2 ebpf start' starts the publisher next to the running daemon (pid 2565442)
PASS topic statistics: 'ros2 ebpf status -v' shows the publisher
PASS topic statistics: a second start leaves the one publisher
PASS topic statistics: a second node by hand ends at once
PASS topic statistics: MetricsMessage on /statistics: period and count of the talker and of the listener, this domain only
PASS topic statistics: the publisher of /statistics is counted in the metrics
PASS topic statistics: disabled by a reload: the publisher ends
PASS topic statistics: 'ros2 ebpf stop' ends the publisher with the daemon
topic statistics: all checks passed
PASS child namespace: talker counted
PASS child namespace: listener counted
PASS child namespace: pid is the daemon's (2792593, 3 inside)
PASS child namespace: exit swept
PASS nested daemon: talker of its own namespace counted
PASS nested daemon: talker of a child namespace counted
PASS nested daemon: talker outside not counted
PASS nested daemon: 2 processes, no unresolved pid
PASS nested daemon: outside talker was running
pid namespaces: all checks passed
```

## 3. Quick check in the development container (the [README demo](../README.md#demo-talker-listener-and-a-service))

```bash
ros2ebpfd --check -c /etc/ros2ebpf/config.yaml
ros2 ebpf start --log-level debug
ros2 run demo_nodes_cpp talker &
ros2 ebpf status
curl -s localhost:9477/metrics | grep chatter
ros2 ebpf stop
```

Expect `17/17 probe links` (one shim) and `ros2_rmw_publish_total{...topic="/chatter"}`; the daemon log is in `~/.ros/log/ros2ebpfd.log`.

## 4. Multi-host test plan (manual)

Prerequisites: two or more hosts on one LAN, `ros2ebpfd` on each (package or container), a collector on one of them, a central Prometheus with the remote-write receiver enabled (`deploy/k8s/central/`, or any `prometheus --web.enable-remote-write-receiver` on a laptop; point the collector's `REMOTE_WRITE_URL` at `http://<laptop>:9090/api/v1/write`).

| # | Step | Expected |
|---|---|---|
| 1 | `ros2ebpf-ctl status -q` on every host | exit 0; `ros2ebpf_host_info` with distinct `host`, correct `arch`/`offset_table` (`<distro>/<arch>`) |
| 2 | collector scraping all hosts | `up{job="ros2ebpf"}` = 1 per host in central, `robot` label set |
| 3 | talker on host A, listener on host B, same domain | `rate(ros2_rmw_publish_total{host="A"}[1m])` ≈ `rate(ros2_rmw_take_total{host="B"}[1m])` |
| 4 | mixed arch (an aarch64 host next to x86_64 ones) | step 3 holds; `offset_table` is `<distro>/aarch64` there; `ros2ebpf_name_read_failures_total` stays 0 |
| 5 | a node in a container on host B | `ros2_process_info{host="B",container!=""}`; counted like any other |
| 6 | `ros2 ebpf status --robot <name>` from the operator machine (fleet.yaml, ssh) | one healthy row per host |
| 7 | expectations with `takers`; stop the listener on B | `Ros2CrossHostLoss` fires within ~3 min; resolves after restart |
| 8 | stop the talker | `Ros2TopicSilent` / `Ros2TopicRateLow` fire; resolve after restart |
| 9 | disconnect host B from the LAN for 3 min | `Ros2ebpfHostDown{host="B"}` fires; no gap in B's series for the time it was still scrapeable |
| 10 | disconnect the collector from central for 10 min | `Ros2ebpfRobotBlind` after 5 min; samples backfill on reconnect (WAL) |
| 11 | `ros2 ebpf stop && ros2 ebpf start` on A while the talker runs | counters continue; `maps_recreated_at_start: false` |
| 12 | two robots with the same domain id and topic names | `Ros2DomainShared` (info) fires; dashboards still separate them by `robot` |
| 13 | upgrade the daemon package on one host | if the map ABI changed: one reset, log line `recreating`; otherwise counters continue |

Record the outcome per row with the Prometheus query used; failures in rows 3–5 point at the probe/offset layer, 6 at the CLI/transport, 7–10 at rules/collector, 11–13 at packaging.
