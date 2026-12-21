---
marp: true
# available themes: gaia, uncover, default
theme: default
title: "ros2ebpf: ROS 2 full observability statistics empowered by eBPF"
header: "***ros2ebpf: ROS 2 statistics empowered by eBPF***"
footer: "by ***[fujitatomoya@github](https://github.com/fujitatomoya)***"
backgroundColor: white
paginate: true
style: |
  section { font-size: 24px; padding: 72px 56px 56px 56px; }
  h1 { color: #234a8a; font-size: 1.55em; margin-bottom: 0.4em; }
  h2 { color: #234a8a; font-size: 1.15em; }
  table { font-size: 0.76em; }
  pre { font-size: 0.7em; }
  li { margin: 0.18em 0; }
  section img { display: block; margin: 0 auto; }
  section.lead h1 { font-size: 2.6em; margin-bottom: 0.1em; }
  section.lead h2 { font-size: 1.3em; color: #c0392b; }
  .small { font-size: 0.8em; }
---

<!-- _class: lead -->

# ***ros2ebpf***

## ROS 2 full observability statistics empowered by eBPF

Publish / take / service-call rates, action goals, results and durations, drop indicators and per-process identity for every ROS 2 process on a host, <span style="color:red;">***without touching, rebuilding or restarting the nodes***</span>.

<https://github.com/fujitatomoya/ros2ebpf>

---

# Background

- A robot in the field raises the same questions every time: is every topic at its rate, are messages lost, and in which process on which host?
- The topic statistics publisher of `rclcpp` was removed from mainline ([ros2/rclcpp#3203](https://github.com/ros2/rclcpp/pull/3203)); what is left is an interface for third-party packages, and the direction is tooling that hooks in from outside.
- Tracing and statistics are different problems.
  - Tracing records **every event**, and a consumer chain (session, trace files, analysis) has to run before a number exists.
  - Statistics need **aggregation at the hook** and a small, bounded export.
- ROS 2 is distributed: a robot is usually several Linux hosts, and a fleet may share a domain ID.
- A metric that cannot say which machine it came from is ambiguous as soon as there is more than one.

---

# Motivation

What an operator should get, on a robot that is already running:

- Publish, take and service request / response **frequency** per endpoint, per process, per host, per robot.
- **Actions** as actions: goals accepted and rejected, results by status, the time from goal to result.
- **Drop indicators** where they are observable: sequence gaps on take, kernel UDP receive-queue drops, publish / take imbalance between hosts.
- <span style="color:red;">***No code change, no rebuild, no restart***</span>, and no DDS participant added to the ROS 2 graph.
- Any RMW implementation, any client library, nodes in containers included.
- Fleet scale with the tools operators already run: Prometheus, Alertmanager, Grafana.
- For the tools written against `rclcpp` topic statistics: the same interface, `statistics_msgs` on `/statistics`, **opt-in**.
- **On demand**: `ros2 ebpf start` when you want to look at a robot, `ros2 ebpf stop` when you are done, the way `ros2 daemon` is started by request.

---

# Comparison to other solutions

| | `ros2 topic hz` | `rclcpp` topic statistics | ros2_tracing (LTTng) | DDS vendor statistics | **ros2ebpf** |
|---|---|---|---|---|---|
| Change to the application | none | code and rebuild | none, a tracing session | per-process configuration | **none** |
| Coverage | the topics you subscribe to | `rclcpp` subscriptions | `rcl` / `rclcpp` / `rmw` tracepoints | one DDS vendor | **every `rmw` endpoint, any RMW, any client library** |
| Effect on the system | a new participant and subscription | statistics messages on a topic | every event is recorded | statistics over DDS | **a trap per call, counters in the kernel** |
| What you get | a number on a terminal | `statistics_msgs` | trace files, post-processing | vendor topics and tools | **Prometheus counters, alerts, dashboards**; `statistics_msgs` too, opt-in |

- ros2_tracing stays the tool for per-message latency and callback analysis; ros2ebpf answers "what is the rate, and is anything lost" with a bounded cost.

---

# eBPF in one page

- **eBPF**: small programs loaded into the running Linux kernel, with no kernel module and no reboot.
- **Verifier**: the kernel rejects a program that could loop forever or read memory unsafely, before it runs.
- **uprobe**: a breakpoint the kernel places on a user-space function, by library inode and offset.
  - Every process that maps the library is covered, whether it started before or after the probe.
  - When no probe is attached, the instruction is untouched: zero cost.
- **BPF maps**: key / value stores in the kernel, shared by the programs and user space.
  - The program aggregates in the map, and user space only reads it when somebody asks.
- **CO-RE + BTF**: one compiled object runs across kernel versions (Linux ≥ 5.8 with BTF).

<span style="color:red;">***Aggregate at the hook, export a counter: exactly the shape statistics need.***</span>

---

# Mechanism: probe the rmw shim

- `librcl.so` links `librmw_implementation.so`, which exports every `rmw_*` symbol and forwards to the vendor library.
- One probe per symbol covers **all RMW implementations and all client libraries**.
- The first argument is a public handle that starts with the RMW identifier and the topic or service name.

| Probe | What is counted |
|---|---|
| `rmw_publish`, `rmw_publish_loaned_message` | publishes, and the inter-publish interval histogram |
| `rmw_take_with_info` (return probe) | takes with `taken == true`, the interval between takes, sequence-number gaps |
| `rmw_send_request`, `rmw_take_response` | service calls, client side; the goal and result calls of an action |
| `rmw_take_request`, `rmw_send_response` | service calls, server side; `accepted` and `status` of an action |
| `rmw_destroy_*`, `sched_process_exit` | cleanup: the counters live with the endpoint |
| `udp_fail_queue_rcv_skb` (kernel tracepoint) | UDP datagrams dropped on a full receive queue |

- The handle offsets are ABI: a table row per distribution and architecture, each checked in CI.

---

# Architecture: one host

![w:1150](./images/ros2ebpf_mechanism.svg)

---

# One `rmw_publish`, step by step

1. The node calls `rmw_publish(pub, msg, …)`; the breakpoint in the shim traps into the kernel.
2. The BPF program looks up `(pid, pub)` in the `endpoints` map.
3. **First sight of this publisher only**: read `implementation_identifier` and `topic_name` from the handle, apply the topic filter, announce the pid on a ring buffer.
4. **Every call**: `count++`, one bucket of the interval histogram, `last_ns = now`, with atomic adds.
5. The node continues and the message goes to DDS unchanged (about 0.3 to 2 µs in total).
6. Off the hot path, the daemon reads `/proc/<pid>/{comm,environ,cgroup}` **once per process**.
7. At scrape time the exporter walks the maps, joins the identity, and writes Prometheus text.

```
ros2_rmw_publish_total{host="main",robot="amr-07",domain_id="5",comm="talker",topic="/chatter"} 1181
ros2_rmw_take_total{host="perception",robot="amr-07",domain_id="5",comm="listener",topic="/chatter"} 1180
ros2_process_info{host="main",robot="amr-07",comm="talker",pid="4211",domain_id="5",rmw="rmw_fastrtps_cpp",container=""} 1
```

---

# Actions: three services and two topics

<style scoped>section { font-size: 22px; }</style>

- `rmw` has no action: `/fibonacci` is `send_goal`, `cancel_goal`, `get_result` (services) and `feedback`, `status` (topics) under `/fibonacci/_action/`.
- The probe recognises them by the end of the name, once per endpoint, and the exporter adds series **by action**.
- It reads `goal_id`, `accepted` and `status`: the first member of their message in the C struct (`rclpy`) and the C++ one (`rclcpp`), so no offset per action type.

| Metric | Type | Meaning |
|---|---|---|
| `ros2_rmw_action_request_total`, `…_response_total` | counter | the three services, by `call` and `side` |
| `ros2_rmw_action_goal_total` | counter | goals by `accepted`: `true` or `false` |
| `ros2_rmw_action_result_total` | counter | results by `status`: `succeeded`, `canceled`, `aborted`, `unknown` |
| `ros2_rmw_action_goal_duration_seconds` | histogram | goal request to result response of the same goal |
| `ros2_rmw_action_feedback_total`, `…_status_total` | counter | the two topics: publishes on the server, takes on the client |

- **Goal duration** is timed on the client and on the server, each with its own clock: the difference is what the transport and the executors add.

---

# Design decisions

<style scoped>section { font-size: 22px; }</style>

- <span style="color:red;">***The daemon never computes a rate.***</span> Counters are monotonic; `rate()` is server-side and can be re-windowed later.
- **On demand, not a permanent service**: every probed call pays the BPF program, so it runs when statistics are wanted.
- **The daemon is not a ROS node**: C and libbpf, no ROS dependency, no DDS participant; the opt-in topic statistics have a node of their own.
- **One branch, every distribution**: Jazzy, Lyrical and Rolling look the same from `rmw`; one daemon probes several at once.
- **Counters live with the endpoint**: a destroyed publisher's series disappears instead of lingering at its last value.
- **Pinned maps**: counters survive `ros2 ebpf stop` / `start`.
- **Identity is explicit**: `host` from the OS, `robot` from the collector, `domain_id` per process; no `pid` on counters.
- **Containers without configuration**: their shims are discovered through `/proc/<pid>/maps`.
- **The exporter is a library with a contract** (the pinned map layout), linked into the daemon by default.

---

# Demonstration

<video controls="controls" width="940" poster="./images/ros2ebpf_demo_poster.png" src="./images/ros2ebpf_demo.mp4"></video>

<span class="small">A C++ talker, a Python listener and an `add_two_ints` pair: `ros2 ebpf status`, Prometheus alerts, the Grafana "ROS 2 demo" dashboard and `ros2 ebpf monitor` ([video](https://github.com/fujitatomoya/ros2ebpf/blob/rolling/docs/images/ros2ebpf_demo.mp4), [step by step](https://github.com/fujitatomoya/ros2ebpf#demo-talker-listener-and-a-service)).</span>

---

# Components

<style scoped>section { font-size: 22px; }</style>

| Component | Package | Form |
|---|---|---|
| `ros2ebpfd` daemon, `ros2ebpf-ctl` | `ros2ebpf_daemon` | C, libbpf CO-RE and BPF C; no ROS dependency; started on demand by the CLI, or a container (Kubernetes DaemonSet) |
| exporter library, `ros2ebpf-exporter` | `ros2ebpf_exporter` | C; the map to Prometheus transform; standalone binary for `exporter.mode: external` |
| `ros2 ebpf` CLI | `ros2ebpf` | Python `ros2cli` extension |
| `topic_statistics` node | `ros2ebpf` | opt-in; Python, `rclpy`; `statistics_msgs` from the daemon's counters |
| control protocol | `ros2ebpf_interfaces` | JSON-RPC schema shared by the CLI and the daemon |
| Prometheus, Alertmanager, Grafana, Alloy | `deploy/` | upstream images, unmodified; our configuration, rules, dashboards and Kubernetes manifests |

- Everything builds with `colcon`, against ROS 2 Jazzy, Lyrical or Rolling, from the one branch `rolling`.
- x86_64 and aarch64; hosts of one robot may differ in architecture and RMW vendor.
- Kubernetes manifests for the robot (a DaemonSet) and for the central side are in `deploy/k8s/`.

---

# Implementation overview

<style scoped>section { font-size: 21px; }</style>

- **BPF programs** (`ros2ebpf_daemon/bpf/`): `rmw_probes.bpf.c` and `udp_drops.bpf.c`.
  - Maps keyed by `(pid, handle)`: `endpoints` (counters, histogram, name), `processes` (identity), a ring buffer for new and exited pids.
  - Topic filters are hashed and evaluated at first sight: an excluded topic costs one lookup and nothing more.
- **Daemon** (`ros2ebpf_daemon/src/`): loader and attacher, shim discovery every 5 s, identity resolver, control socket, configuration reload without detaching.
  - One thread, one epoll loop, non-blocking connections: a `monitor` that stays connected never holds up a scrape.
- **Exporter** (`ros2ebpf_exporter/`): `maps.h` is the contract shared by BPF, daemon and exporter, with an ABI number checked at start.
- **Probe families** can be attached and detached at runtime: `publish`, `take`, `services`, `udp_drops`; actions follow their services and topics.
- **Log**: stderr and the systemd journal of the host (native protocol, no `libsystemd`): `journalctl -t ros2ebpfd` has it after the container is gone.
- **Self-health is exported too**: links attached vs configured, map occupancy, read failures, scrape duration.

---

# The `ros2 ebpf` CLI

![w:760](./images/ros2ebpf_monitor.png)

| Verb | What it does |
|---|---|
| `start` / `stop` | spawn the daemon (and the opt-in statistics node) detached / ask it to exit; counters stay pinned |
| `status`, `doctor` | health, readiness and where the log goes; kernel, BTF, bpffs, capabilities, shim symbols |
| `top`, `monitor` | live rates without Prometheus or a browser; `monitor` is the full-screen terminal view above |
| `enable` / `disable`, `reload`, `reset` | probe families at runtime; re-read the configuration; restart the counters from zero |
| `config`, `expectations capture` | edit `config.yaml` with validation; write expected rates from what is observed now |

- `--host` (ssh or HTTP) and `--robot` (from `fleet.yaml`) run the same verbs across hosts; no DDS involved.

---

# Metrics

<style scoped>table { font-size: 0.7em; }</style>

| Metric | Type | Source |
|---|---|---|
| `ros2_rmw_publish_total` | counter | `rmw_publish`, `rmw_publish_loaned_message` |
| `ros2_rmw_publish_period_seconds` | histogram | interval between two publishes of one publisher |
| `ros2_rmw_take_total` | counter | `rmw_take_with_info` with `taken == true` |
| `ros2_rmw_take_seq_gap_total`, `…_seq_lost_total` | counter | gaps in the publication sequence number, where the RMW fills it |
| `ros2_rmw_service_request_total`, `…_response_total` | counter | `side="client"` and `side="server"` of the same call |
| `ros2_rmw_action_*` | both | by action: calls, goals, results by status, goal duration |
| `ros2_udp_rcvbuf_drop_total{port,comm}` | counter | kernel UDP receive-queue drops, by local port |
| `ros2_topic_expected_hz`, `ros2_topic_expected_takers` | gauge | `expectations.yaml`, per robot |
| `ros2_process_info`, `ros2ebpf_host_info` | gauge = 1 | identity: pid, rmw, container; arch, kernel, offset table |
| `ros2ebpf_probes_attached`, `ros2ebpf_map_entries`, … | both | daemon and exporter self-health |

- Labels: `host` and `robot` on every series; `domain_id`, `comm` and `topic` / `service` / `action` on endpoint series.

---

# Topic statistics on a ROS topic (opt-in)

<style scoped>section { font-size: 22px; }</style>

- For the tools written against the topic statistics `rclcpp` had until [ros2/rclcpp#3203](https://github.com/ros2/rclcpp/pull/3203): `statistics_msgs/msg/MetricsMessage` on `/statistics`.
- **Opt-in** (`topic_statistics.enabled`): one topic with a message per endpoint and period does not scale the way a scrape does.
- The daemon stays a plain C process: the `topic_statistics` node of the `ros2ebpf` package reads `snapshot` over the control socket once per period and publishes the difference.

| Field | Value |
|---|---|
| `measurement_source_name` | `host:comm:topic` by default: `main:listener:/chatter` |
| `metrics_source`, `unit` | `publish_period` for a publisher, `message_period` for a subscription; `ms` |
| `AVERAGE`, `SAMPLE_COUNT` | the mean interval and the number of intervals in the window |
| `MAXIMUM`, `MINIMUM`, `STDDEV` | NaN: the probes keep a count and a sum per endpoint, not the extremes |

```bash
ros2 ebpf config set topic_statistics.enabled true
ros2 ebpf start                # starts the node next to the daemon; `ros2 ebpf stop` ends both
ros2 topic echo /statistics    # in the ROS domain of the shell above
```

---

# Prometheus, Alertmanager and Grafana: the fleet

![w:1150](./images/ros2ebpf_fleet.svg)

---

# Prometheus and Alertmanager

![bg right:44% 94%](./images/ros2ebpf_alerts.png)

- Expected rates are **data**: `expectations.yaml`, exported as `ros2_topic_expected_hz`.
- One generic rule then covers every robot and topic:

```yaml
- alert: Ros2TopicRateLow
  expr: |
    robot_topic:ros2_rmw_publish:rate30s
      < on (robot, topic) group_left ()
        (0.8 * ros2_topic_expected_hz)
  for: 1m
```

- **Topics**: rate low, silent, cross-host loss, sequence gaps, UDP drops.
- **The observer itself**: host down, robot blind, probes missing.
- 12 alert rules in `deploy/prometheus/rules/ros2.yaml`.

---

# Grafana

![bg right:50% 95%](./images/ros2ebpf_grafana.png)

Dashboards are provisioned from `deploy/grafana/`, folder **ROS 2**:

- **ROS 2 fleet**: robots reporting, hosts down, topics below expectation, firing alerts.
- **ROS 2 robot**: rate against expectation, cross-host takes against publishes, action results by status and goal duration.
- **ROS 2 host**: rates per process and topic, inter-publish interval heatmap.
- **ros2ebpf daemon health**: probe links, map entries, failures.
- **ROS 2 demo**: the single-host dashboard of the README demo, on the right.

---

# Cost model

| | LTTng-UST tracepoint | uprobe + BPF (ros2ebpf) |
|---|---|---|
| Per hit, enabled | about 0.1 to 0.3 µs, no kernel entry | about 0.3 to 2 µs, a trap into the kernel |
| Disabled | one branch | nothing: the instruction is untouched |
| Aggregation | none: stream and post-process | in kernel maps |
| Always-on cost | event rate × consumer + I/O | event rate only, bounded |
| Per-process identity | not applicable | one `/proc` read per process lifetime, off the hot path |

- At typical ROS rates (≤ 1 kHz per publisher) the probe is below 0.2 % of the period.
- The cost is per host and does not grow with the number of hosts on the domain.
- The series count does grow (hosts × processes × endpoints): `topics.exclude`, shorter histogram bounds, or dropping the buckets at the collector keep it in hand.
- <span style="color:red;">***A single hit costs more than a tracepoint; what is saved is everything after the hit.***</span>

---

# What is missing, and the plan

<style scoped>section { font-size: 22px; }</style>

- **Intra-process publishes** bypass `rmw_publish` and are not counted; next: the `rclcpp_intra_publish` tracepoint, and node names as a label.
- **Drops inside DDS** are invisible from outside; sequence gaps on take are the proxy, where the RMW fills `publication_sequence_number` (Fast DDS, Connext), and exact for single-publisher topics only.
- **Cross-host loss is a rate inequality**, not a per-message match: hosts do not share a clock.
- **Message sizes** do not pass through the shim: `rmw` gets a typed struct, and the vendor library serializes it.
- **Actions**: a goal is timed only when it starts while the probes are attached; no view in `top` / `monitor` and no alert rule yet.
- **Domain ID** comes from the environment only; next: `rcl_init`, for processes that set it through init options.
- **Sinks**: Prometheus text, and opt-in `statistics_msgs` on `/statistics` with the mean period and the count only; OTLP push is what the external exporter mode is for.
- **Platform**: Linux only, ROS 2 Jazzy, Lyrical and Rolling; packages are not yet released to the ROS build farm.
- **Offsets are ABI, not API**: a row per distribution, checked in CI against its `rmw`, is the mitigation; a small stable hook in `rcl` or the `rmw` shim would be the fix.

---

<!-- _class: lead -->

# [Everything Here!!!](https://github.com/fujitatomoya/ros2ebpf)

<span style="color:red;">***Issues/PRs Welcome***</span>

[README](https://github.com/fujitatomoya/ros2ebpf#readme) with the demo, [design](https://github.com/fujitatomoya/ros2ebpf/blob/rolling/docs/design.md), [metrics](https://github.com/fujitatomoya/ros2ebpf/blob/rolling/docs/metrics.md), [deployment](https://github.com/fujitatomoya/ros2ebpf/blob/rolling/docs/deployment.md)

## Happy ROSing !!!
