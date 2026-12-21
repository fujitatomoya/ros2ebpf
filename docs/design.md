# ros2ebpf — ROS 2 endpoint statistics via eBPF, on demand

Design note, rev. 4 — 2026-11-04.

- rev. 1 (2026-10-07): initial design.
- rev. 2 (2026-11-04): multi-host / multi-robot identity (`host`, `machine_id`, `robot`, `domain_id`).
- rev. 3 (2026-11-04): restructured around the project's components — `ros2 ebpf` CLI, `ros2ebpfd` daemon, statistics exporter (placement decided in §5), Prometheus / Alertmanager — with repository layout, interfaces between components, and the deployment procedures (hosts and Kubernetes).
- rev. 4 (2026-11-04): implementation notes (§13) recording where the first implementation deviates from or refines rev. 3, after the end-to-end run against ROS 2 nodes in a container.
- rev. 5 (2026-11-14): ROS 2 Rolling only (#15): one offset table row per architecture, checked against mainline in CI; a shim of another distro is refused; everything builds and runs in containers on Ubuntu 26.04.
- rev. 6 (2026-12-08): ROS 2 actions (#17, §4.5): the services and topics of an action are recognised by name and exported by action, with goals accepted and rejected, results by status and the time from goal to result.
- rev. 7 (2026-12-21): topic statistics on a ROS topic (#31, §5.1): opt-in, `statistics_msgs/msg/MetricsMessage` on `/statistics`, published by a node of the CLI package from the daemon's counters.
- rev. 8 (2026-12-21): ROS 2 Jazzy, Lyrical and Rolling from the one branch (#24), which replaces "Rolling only" of rev. 5: an offset table row per distribution and architecture, each checked in CI against the rmw of its distribution; one daemon probes the shims of several distributions.

## 1. Motivation

- `rclcpp` topic statistics is being removed from mainline (ros2/rclcpp#3203, with companion removals of `libstatistics_collector` and the demo).
  The ROSCon decision was to remove it entirely and rely on tooling that hooks into tracepoints.
- Tracing (ros2_tracing / LTTng) and statistics are different problems:
  - Tracing records every event into a ring buffer; a consumer chain (`lttng-consumerd` → CTF → babeltrace → analysis) is required before a number exists.
    Every stage scales with event rate.
    Good for post-hoc analysis, wrong shape for always-on metrics.
  - Statistics need aggregation at the hook and a tiny, bounded export.
    This is exactly the eBPF model: the probe program aggregates into BPF maps in kernel context, and user space only reads the maps at scrape time.
- Operators need to detect, with Prometheus + Alertmanager:
  - publish / take / service call frequency per endpoint, per host, per robot
  - message drops, where they are observable, including loss between hosts of one robot
  - without changing or restarting application code, against shipped Debian binaries.
- ROS 2 is distributed.
  A robot is usually several Linux hosts, a fleet may share a domain ID, and an eBPF probe only sees the kernel it is loaded into.
  Any metric that cannot say which machine it came from is ambiguous as soon as there is more than one.

## 2. Requirements

| # | Requirement | Notes |
|---|-------------|-------|
| R1 | Publish frequency per topic per process | counter + inter-publish-interval histogram |
| R2 | Take frequency per subscription | counter |
| R3 | Service request/response frequency | `rmw_send_request`, `rmw_send_response` |
| R4 | Drop detection | sequence-number gaps on take; kernel UDP socket drops; cross-host publish/take imbalance |
| R5 | No node code changes, no restarts, no DDS participant in the agent | attach to `librmw_implementation.so` |
| R6 | Fleet-scale (10+ robots, several hosts each), survives intermittent links | per-robot collector + `remote_write` |
| R7 | Expected rates expressed as data, one generic alert rule | `ros2_topic_expected_hz` keyed by robot + topic |
| R8 | Agent health is itself observable | probes attached, map occupancy, read failures |
| R9 | Every series carries host, robot and domain identity | `host` + `machine_id` from the OS, `robot` from operator config, `domain_id` per process |
| R10 | Hosts of one robot may differ in RMW vendor and CPU architecture | per-architecture offset table; identity exported, not assumed |
| R11 | Operable through `ros2cli` like any other ROS 2 tool | `ros2 ebpf <verb>` |
| R12 | Reference deployment that a user can bring up end to end | Kubernetes manifests for the robot (DaemonSet) and the central side, Alloy config for a plain host |
| R13 | Action statistics per action, on the client and on the server | goal / cancel / result request and response frequency, goals accepted and rejected, results by status, goal duration histogram, feedback counters (§4.5) |

## 3. Components and architecture

The project has four components.
Two are built here, one is a thin layer whose placement is decided in §5, and one is upstream software used as-is with a documented setup.

| Component | What it is | Runs where | Language / form |
|---|---|---|---|
| **`ros2 ebpf` CLI** (`ros2ebpf` package) | `ros2cli` verb extension; controls and queries the daemon | operator shell, any host of the robot | Python, `ros2cli` entry point |
| **`ros2ebpfd` daemon** (`ros2ebpf_daemon`) | probe core: loads BPF programs, attaches uprobes/tracepoints, owns maps, resolves identity | one per Linux host, started on request by the CLI, or as a container (DaemonSet) | C (libbpf, CO-RE) + BPF C |
| **Statistics exporter** (`ros2ebpf_exporter`) | turns BPF map contents into Prometheus exposition (and other formats later) | in-process inside `ros2ebpfd` by default; separable (§5) | C library + optional standalone binary |
| **Prometheus / Alertmanager / Grafana** | storage, rate computation, alerting, dashboards | per-robot collector + central server | upstream, unmodified; config and manifests in `deploy/` |

Deployment unit: **host**.
Aggregation unit: **robot**.
Correlation scope: **(robot, domain_id)**.

```mermaid
flowchart LR
    subgraph robot["Robot (x10): several hosts, one or more domains"]
        direction TB
        subgraph hostA["Host A: main computer (x86_64, Rolling, rmw_fastrtps)"]
            direction TB
            subgraph procA["ROS 2 processes (unmodified)"]
                nodeA["rclcpp / rclpy node"] --> rclA["librcl.so"]
                rclA --> shimA["librmw_implementation.so"]
                shimA --> rmwA["vendor rmw"]
            end
            subgraph kernelA["Linux kernel A"]
                uprobeA["uprobes on shim symbols"] --> bpfA["BPF programs"] --> mapsA[("BPF maps<br/>pinned in /sys/fs/bpf/ros2ebpf")]
            end
            shimA -. int3 .-> uprobeA
            subgraph daemonA["ros2ebpfd (host A)"]
                loaderA["loader / attacher"]
                identA["identity resolver<br/>host, machine_id, pid→domain_id"]
                expA["exporter module<br/>/metrics"]
                ctlA["control socket<br/>/run/ros2ebpf/control.sock"]
            end
            loaderA --> uprobeA
            mapsA --> expA
            identA --> expA
        end
        subgraph hostB["Host B: perception (aarch64, Rolling, rmw_cyclonedds)"]
            direction TB
            procB["ROS 2 processes"] -.-> kernelB["kernel B: uprobes + maps"]
            kernelB --> daemonB["ros2ebpfd (host B)<br/>/metrics"]
        end
        hostA <-- "DDS over LAN (same domain)" --> hostB
        cli["ros2 ebpf CLI<br/>status / enable / disable / reload / top"]
        cli -- "local: unix socket<br/>remote: --host, ssh or HTTP" --> ctlA
        collector["Prometheus agent / Grafana Alloy<br/>scrapes every host of this robot, local WAL"]
        expA --> collector
        daemonB --> collector
    end
    subgraph server["Central"]
        prom["Prometheus / Mimir<br/>rate(), cross-host joins, alert rules"]
        am["Alertmanager"]
        graf["Grafana"]
        prom --> am
        prom --> graf
    end
    collector -- "remote_write<br/>external label robot=…" --> prom
```

### 3.1 Repository layout

```
ros2ebpf/
├── ros2ebpf/                  # ros2cli verb extension (Python, ament_python)
│   ├── ros2ebpf/verb/         # status, enable, disable, reload, top, config, expectations, doctor, metrics
│   ├── ros2ebpf/api/          # control-protocol client: unix socket, ssh, http; fleet.yaml; rate computation
│   ├── ros2ebpf/topic_statistics.py   # the opt-in node that publishes statistics_msgs/msg/MetricsMessage (§5.1)
│   └── setup.py               # entry_points: ros2cli.command -> "ebpf"
├── ros2ebpf_daemon/           # ros2ebpfd (C, libbpf, CMake; no ROS dependency)
│   ├── bpf/                   # BPF C programs: rmw_probes.bpf.c, udp_drops.bpf.c, vmlinux_min.h
│   ├── src/                   # loader (probes.c), identity, control socket, config, offsets, main, ros2ebpf-ctl
│   ├── offsets/               # struct offset table tooling (gen.sh): <distro>/<arch> rows
│   └── config/                # config.example.yaml, expectations.example.yaml
├── ros2ebpf_exporter/         # map reader + Prometheus exposition (C library + ros2ebpf-exporter binary)
│   └── include/ros2ebpf/maps.h   # THE map contract shared by BPF, daemon and exporter
├── ros2ebpf_interfaces/       # control protocol (JSON-RPC over unix socket) schema + docs
├── deploy/
│   ├── alloy/                 # collector configuration for a robot host
│   ├── k8s/                   # DaemonSet for ros2ebpfd + Alloy; central Prometheus/Alertmanager/Grafana manifests
│   ├── prometheus/            # rules/ros2.yaml, alertmanager.yml, prometheus.yml (central), prometheus-local.yml (one host)
│   └── grafana/               # provisioning + dashboards: fleet, robot, host, daemon health
├── docker/                    # Dockerfile: the ros2ebpfd image of the Kubernetes DaemonSet
├── scripts/github_workflows.sh  # CI, per distribution: build, tests, end-to-end
└── docs/
```

`ros2ebpf_daemon` and `ros2ebpf_exporter` have no dependency on a ROS 2 installation: they are plain Debian packages (`ros2ebpf-daemon`, `ros2ebpf-exporter`) that can be installed on a host with only the shipped ROS binaries.
`ros2ebpf` (CLI) is a normal ROS 2 package released through the buildfarm.

### 3.2 Interfaces between components

| From → To | Interface | Notes |
|---|---|---|
| CLI → daemon | JSON-RPC over unix socket `/run/ros2ebpf/control.sock` | group `ros2ebpf`, mode 0660; verbs map 1:1 to RPC methods |
| CLI → remote daemon | same protocol over `ssh <host> ros2ebpf-ctl rpc` or optional HTTP on `:9478` | `--host` / `--robot` flags; no DDS involved |
| daemon → kernel | libbpf: `bpf_program__attach_uprobe_opts`, `tp_btf` tracepoints, pinned maps | maps under `/sys/fs/bpf/ros2ebpf/` |
| daemon → exporter | pinned BPF maps + pinned `processes` identity map | the only contract the exporter depends on; allows out-of-process exporter |
| exporter → collector | Prometheus text exposition on `:9477/metrics` | `host` label on every series |
| collector → central | `remote_write` with `robot` external label | WAL buffers link loss |
| central → operator | Alertmanager receivers, Grafana | rules in `deploy/prometheus/rules/ros2.yaml` |
| daemon → `topic_statistics` node → ROS graph (opt-in, §5.1) | `config` and `snapshot` of the control protocol, once per period; `statistics_msgs/msg/MetricsMessage` on `/statistics` | the only DDS participant of the project, and only when `topic_statistics.enabled` is set |

## 4. `ros2ebpfd` daemon (probe core)

### 4.1 Responsibilities

- Not a ROS node: no rclpy, no DDS participant, no sourced workspace at runtime.
- Inputs: zero or more shim paths (`librmw_implementation.so`), the struct offset table (a row per distribution and architecture), `/etc/ros2ebpf/config.yaml`.
- **Attach**: resolves symbols to inode+offset (PID-independent, so processes started later are covered), verifies that the ELF exports the expected `rmw_*` symbols, and attaches `rmw_*` uprobes/uretprobes, `rmw_destroy_*` cleanup probes, `sched_process_exit`, and the UDP drop tracepoint.
  Shims used by containers are discovered through `/proc/<pid>/maps` (§13).
- **Maps**: pinned under `/sys/fs/bpf/ros2ebpf/` so counters survive daemon restarts and so a separate reader can open them.
- **Identity** (§4.3): host-level facts once at start, per-process facts once per PID.
- **Control**: unix-socket RPC for the CLI; SIGHUP reloads config (filters, expectations) without detaching; enabling/disabling a probe family at runtime attaches/detaches links, maps stay.
  Every connection (control socket, control HTTP, `/metrics`) is non-blocking and waits in the one loop of the daemon, so a client that stays connected, such as `ros2 ebpf monitor`, holds up neither a scrape nor another client (§13).
- **Export**: runs the exporter module in-process by default (§5).
- **Log**: lines on stderr and structured records in the systemd journal of the host (§13), so that the log outlives the container the daemon ran in.
- Idle between scrapes; no polling of maps.

### 4.2 Why the rmw shim

`librcl.so` links to `librmw_implementation.so`, which exports every `rmw_*` symbol and forwards to the loaded vendor library.
One probe per symbol therefore covers all RMW implementations and all client libraries (rclcpp, rclpy, rclrs).
The first argument of each call is a public `rmw/types.h` struct carrying the name:

| Symbol | arg0 type | name field |
|--------|-----------|------------|
| `rmw_publish`, `rmw_publish_loaned_message` | `rmw_publisher_t *` | `topic_name` (offset 16 on LP64: x86_64 and aarch64) |
| `rmw_take_with_info` (uretprobe) | `rmw_subscription_t *` | `topic_name` (offset 16) |
| `rmw_send_request`, `rmw_take_response` | `rmw_client_t *` | `service_name` |
| `rmw_take_request`, `rmw_send_response` | `rmw_service_t *` | `service_name` |
| `rmw_destroy_publisher` / `rmw_destroy_subscription` / ... | handle is **arg1** (arg0 is the node) | cleanup |

Offsets are ABI, verified per distribution and architecture in CI, each row against the `rmw` of its distribution (`offsets/gen.sh`), and at runtime (the probe also reads `implementation_identifier` from offset 0 of every handle; a value not starting with `rmw_` is reported as `ros2ebpf_unknown_rmw_processes`).
Mixed fleets are the norm, so the table is keyed by both and the daemon exports which entry it used.

### 4.3 Host, robot and domain identity

| Label | Meaning | Source | Set by |
|---|---|---|---|
| `host` | which kernel the probe ran in | `/proc/sys/kernel/hostname` (config / `ROS2EBPF_HOST` override) | daemon, on every series |
| `machine_id` | stable identity across renames / reimages | `/etc/machine-id` | daemon, in `ros2ebpf_host_info` only |
| `robot` | the physical unit operators reason about | operator config | collector `remote_write` external label (fallback: `robot:` in daemon config) |
| `domain_id` | the ROS 2 graph the process is part of | per process | daemon, on every endpoint series |

Per-process facts are resolved once per PID (the BPF program pushes unseen PIDs to a ring buffer, the daemon reads `/proc/<pid>/{comm,environ,cgroup,stat}` off the hot path) and dropped on `sched_process_exit`: `comm`, `domain_id` (`ROS_DOMAIN_ID`, default `0`, `unknown` if `environ` is unreadable), `rmw` (`RMW_IMPLEMENTATION`, or the shim's identifier read by the probe), `localhost_only`, `container` (from the cgroup path).
The PIDs are those of the daemon's pid namespace (that of `/proc/self/ns/pid`, set before the programs load), the namespace whose `/proc` the daemon reads: `bpf_get_current_pid_tgid()` gives the initial namespace's PID, a different number when the daemon's namespace is a nested one (a WSL2 distro, a kind node). The daemon's namespace and its descendants are counted.
In the initial namespace (bare metal, `--pid host`, `hostPID: true`) `bpf_get_current_pid_tgid()` is already the right number for every task, containers included, so the programs use it as it is and a hit costs nothing more.
In a nested namespace `bpf_get_ns_current_pid_tgid()` covers a task in the namespace itself, and for any other task the programs look for the daemon's namespace in the pid chain of the task's thread group leader (`struct pid::numbers[]`, root to leaf, CO-RE), which holds the number of a container's process in the namespace above it. A task outside the daemon's namespace and its descendants (a process on the host, or in a sibling container, when the daemon's container has its own namespace) has no number there and is not counted, since the daemon could not resolve it.
Reading `environ` needs `PTRACE_MODE_READ`, hence `CAP_SYS_PTRACE` in the unit file.
Containerised nodes have their shim resolved through `/proc/<pid>/root`.
Every host keeps its own monotonic clock; cross-host correlation is done on rates over the same window, never on timestamps.

### 4.4 Data flow for one `rmw_publish`

```mermaid
sequenceDiagram
    participant N as Node thread (host A)
    participant K as Kernel uprobe
    participant B as BPF program
    participant M as BPF maps
    participant D as ros2ebpfd (identity + exporter)
    participant P as Collector

    N->>K: call rmw_publish(pub, msg, alloc) hits int3
    K->>B: run prog with saved regs (rdi / x0 = pub)
    B->>M: lookup (pid, pub_ptr) in endpoints
    alt first sight of this publisher
        B->>B: bpf_probe_read_user_str(pub->implementation_identifier, pub->topic_name)
        B->>M: endpoint_info[(pid,pub_ptr)] = {kind, flags, name, rmw_id}
        B->>M: events ring buffer <- NEW_PID (if pid unseen)
    end
    B->>M: count++, period histogram bucket++, period_sum += dt, last_ns = now
    Note over B,M: a take does the same without the histogram: count++, period_sum += dt, last_ns = now
    K-->>N: execute displaced instruction, return (~0.3–2 µs total)
    Note over N: message continues to DDS unchanged
    D->>D: drain events: /proc/pid/{comm,environ,cgroup} -> processes map
    P->>D: GET /metrics (every 15 s)
    D->>M: iterate endpoints, join endpoint_info + processes
    D-->>P: ros2_rmw_publish_total{host,domain_id,comm,topic} ...
    Note over P: collector adds robot=… on remote_write
```

Key properties: the name read happens once per publisher, the `/proc` read once per PID; counters are updated with atomic adds; `rmw_destroy_*` deletes keys in the probe and `sched_process_exit` triggers a user-space sweep; topic filters are applied in the BPF program (hashed exclude list, evaluated at first sight and stored as a flag) so excluded topics cost one hash lookup and nothing more.

### 4.5 Actions

rmw has no action.
`rcl_action` builds an action `/fibonacci` out of three services and two topics under `/fibonacci/_action/`, so every action already passes through the probes of §4.2, as five endpoints with long names.
The probe gives them a role at first sight, from the end of the name, and the exporter adds the `ros2_rmw_action_*` series with the action name as a label (§7); the endpoints stay in the topic and service series as well, since that is what they are for rmw.

| Endpoint | rmw entity (client side / server side) | What the probe adds to the count |
|---|---|---|
| `<action>/_action/send_goal` | client / service | start of the goal; `accepted` of the response |
| `<action>/_action/cancel_goal` | client / service | — |
| `<action>/_action/get_result` | client / service | `status` of the response; time since the goal request |
| `<action>/_action/feedback` | subscription / publisher | — |
| `<action>/_action/status` | subscription / publisher | — |

The message contents come from the layout rosidl gives every action: `goal_id` (a 16-byte UUID) is the first member of the send_goal and of the get_result request, `accepted` the first member of the send_goal response, `status` the first member of the get_result response.
They are at offset 0 of the struct rmw is handed, the C one (rclpy) as the C++ one (rclcpp), so no per-type offset is needed.

Goal duration, the time from the goal request to the result response of the same goal:

```mermaid
sequenceDiagram
    participant C as Action client process
    participant BC as BPF (client host)
    participant S as Action server process
    participant BS as BPF (server host)

    C->>BC: rmw_send_request(send_goal, goal_id G)
    Note over BC: goals[(pid, client, G)] = t0
    C->>S: send_goal request
    S->>BS: rmw_take_request(send_goal, goal_id G) returns
    Note over BS: goals[(pid, server, G)] = t0'
    S->>BS: rmw_send_response(send_goal, accepted)
    S->>C: send_goal response
    C->>BC: rmw_take_response(send_goal) returns: accepted++
    C->>BC: rmw_send_request(get_result, goal_id G) returns sequence n
    Note over BC: result_reqs[(pid, client handle, n)] = t0
    C->>S: get_result request
    S->>BS: rmw_take_request(get_result, G, request id r) returns
    Note over BS: result_reqs[(pid, service handle, r)] = t0'
    Note over S: goal executes, feedback and status published
    S->>BS: rmw_send_response(get_result, request id r, status)
    Note over BS: status++, duration sample now - t0'
    S->>C: get_result response
    C->>BC: rmw_take_response(get_result, sequence n) returns
    Note over BC: status++, duration sample now - t0
```

The two maps (`goals`, `result_reqs`) are LRU hashes private to the programs: a goal that is rejected or whose result nobody requests costs an entry until it is the oldest, and nothing has to be cleaned up when a process exits.
The response is matched to its request by the rmw request id (`rmw_request_id_t`: sequence number, and writer guid on the server, where several clients have their own sequences), which is why `rmw_send_request` has a return probe: the sequence number is an output of the call.
Each host times the goal with its own clock, between two calls of one process: nothing is correlated across hosts, and the difference between the client and the server histogram of one action is what the transport and the executors add.

Costs: the role is decided once per endpoint on the cold path; on the hot path an endpoint that is not part of an action pays one branch, plus the return probe on `rmw_send_request` (a map lookup that misses).
Limits: the goal must start while the probes are attached, and the process that sends the goal must be the one that requests the result (§11).

## 5. Statistics exporter: placement decision

The question is whether "turn maps into Prometheus text" is part of the daemon or a separate component.
Considerations:

| | In-process (exporter module linked into `ros2ebpfd`) | Separate process (`ros2ebpf-exporter` reading pinned maps) |
|---|---|---|
| Privileges | one privileged process | reader still needs `CAP_BPF` to open pinned maps (or bpffs ACLs); little privilege is actually shed |
| Identity join | pid table is in daemon memory, trivially available | must be pinned as a BPF map too, or served over IPC |
| Failure modes | exporter bug can take the probe core down | daemon keeps counting while exporter restarts |
| Multiple formats / sinks | Prometheus only, or compile-time options | Prometheus, OTLP push, ROS 2 topic (`/ros2ebpf/statistics`) each as their own reader |
| Operational surface | one unit, one port, one config | two units to keep in sync; CLI `status` must check both |
| Scrape cost | reads maps directly | same, through the pinned fds |

**Decision.**
The exporter is a **library with a stable input contract** (the pinned map layout in `ros2ebpf/maps.h` plus the pinned `processes` map), shipped as its own package `ros2ebpf_exporter`, and the daemon **links it in and serves `/metrics` itself by default**.
Reasons:

1. A separate process does not actually reduce privilege: opening a pinned map needs `CAP_BPF`.
2. One privileged process is what operators have to reason about on 30+ hosts; two is worse.
3. The identity join is cheap in-process and awkward over IPC.

What the split still buys is kept by making the contract explicit: the daemon pins the identity table as a BPF map alongside the counters, so `ros2ebpf-exporter` can also run standalone (`exporter: {mode: external}` in config disables the in-process HTTP server) for cases that need it: an OTLP sink (the ROS-topic sink became a node over the control protocol instead, §5.1), a hardened host where the HTTP listener must run as a different user, or debugging the daemon without a collector.
The CLI's `status` reports which mode is active and whether the exporter endpoint answers.

Implementation rule that follows: **the daemon never computes a rate**.
Counters are monotonic, the scrape interval sets the time resolution, `rate()` is server-side and re-windowable.
The exporter is a pure map-to-text transform; everything derived lives in Prometheus.

### 5.1 Topic statistics on a ROS topic (#31)

The second sink: the same counters as `statistics_msgs/msg/MetricsMessage` on `/statistics`, for tools written against the topic statistics rclcpp had until [ros2/rclcpp#3203](https://github.com/ros2/rclcpp/pull/3203).
It is **opt-in** (`topic_statistics.enabled`, false by default): it is not what most installations need, and a single topic that carries a message per endpoint and period does not scale to a system with many subscriptions the way a scrape does.

Placement: a node of the `ros2ebpf` package (`ros2 run ros2ebpf topic_statistics`), not the daemon and not a reader of the pinned maps.

| | In the daemon | A reader of the pinned maps (the external exporter of the table above) | A node over the control protocol (chosen) |
|---|---|---|---|
| ROS dependency | `ros2ebpfd` links rcl and an RMW implementation: no longer a plain package, no longer installable on a host with only the shipped binaries | a second C program against rcl | none added to the daemon or the exporter; the CLI package is a ROS package already |
| Privileges | a DDS participant inside the one root process | root (`CAP_BPF`) to open the maps, to publish a topic | the user of `ros2 ebpf start`; the control socket is all it reads |
| The daemon probing itself | its own publishes go through the probed shim | no | no; the node is one more ROS process, counted like any other |
| Identity join | in memory | from the pinned `processes` map | done by the daemon: `snapshot` is already joined |
| When disabled | code and a library in the daemon nonetheless | nothing runs | nothing runs |

The daemon's part is the configuration: it parses and validates the `topic_statistics` section and reports it in `status` and `config`, so one file configures a host and `reload` applies to both.
`ros2 ebpf start` starts the node when the section is enabled and `ros2 ebpf stop` ends it; the node also ends by itself when its daemon is gone (the control socket is another file) or when a reload disables the section, and there is one per daemon (an abstract unix socket named after the target is the lock, and tells the pid).

The node reads `snapshot` once per period and publishes the difference between two reads, per measurement source ([metrics.md](metrics.md#topic-statistics-on-a-ros-topic)): the number of intervals and their mean.
This is the one place of the project where something derived leaves a host, and it stays out of the daemon: the rule above holds for `ros2ebpfd`, which exports counters only.
For the mean interval of a subscription the take probe adds the time since the previous take to `period_sum_ns`, as the publish probe always did; there is no histogram for takes and no change of the map layout.
Minimum, maximum and standard deviation of a window are not known from a count and a sum, and are published as NaN, the value the message defines for "no data".

`rosgraph_monitor_msgs/msg/TopicStatistics` (ros-tooling/graph-monitor) is the other message in use for this; it is not part of the ROS 2 core repositories, and a second message type on the same data is a small addition to the node when it is needed.

## 6. `ros2 ebpf` CLI

A `ros2cli` command extension (`ros2 ebpf`), installed like `ros2 topic` or `ros2 node`.
It talks to the daemon over the control socket and never to DDS, so it works even when no ROS process is running and does not create a participant.

| Verb | Effect |
|---|---|
| `ros2 ebpf status [-v] [-q] [--host H \| --robot R]` | attached probes, map occupancy, exporter mode and health, resolved identity (host, machine_id, robot, domains seen), offset table in use |
| `ros2 ebpf enable <publish\|take\|services\|udp_drops>` / `disable` | attach/detach a probe family at runtime; counters are kept (the endpoints of an action follow the families of their services and topics) |
| `ros2 ebpf reload` | SIGHUP-equivalent: reread filters, expectations; no detach |
| `ros2 ebpf top [--topic T] [--domain D] [--kind K] [--once]` | live per-endpoint rates computed client-side from two map reads; for bench use only (the server does this in production) |
| `ros2 ebpf config show\|get\|set <key> <value>\|keys` | edit `/etc/ros2ebpf/config.yaml` with validation, then `reload` |
| `ros2 ebpf expectations capture --duration 60s [--takers]` | observe current rates and write `expectations.yaml` as a starting point |
| `ros2 ebpf doctor` | checks kernel version, BTF, bpffs, capabilities, shim symbols, daemon and exporter reachability; prints what would fail at attach |
| `ros2 ebpf metrics [--grep S]` | the exposition the daemon would serve, through the control socket |

`--robot R` fans out to every host listed under that robot in `/etc/ros2ebpf/fleet.yaml` and prints a merged table.
`--host` accepts ssh targets (`user@host`), `host:9478` (HTTP control) and `unix:///path`.
Output is tabular by default and `--format json` for scripting; `status` exit code is non-zero when any probe family requested in config is not attached, so it can be used as a readiness check (`ros2ebpf-ctl status -q` does the same without ROS, for container probes).

`ros2 ebpf monitor` is the terminal UI for the case where nobody wants to set up Prometheus and Grafana just to look: a curses view of endpoint rates (with a sparkline of the last intervals), the processes behind them, and the daemon health, switched with single keys the way k9s does it, filtered with `/`.
Colour is used in this mode only; every other verb prints plain text.
The view model (`ros2ebpf/monitor.py`) has no terminal code and is unit-tested; `--once` prints one frame as text for scripts and CI.

## 7. Metrics

Label contract: `robot` (collector) and `host` (daemon) on everything; `domain_id` and `comm` on all endpoint series; `topic` / `service` fully expanded as seen by rmw; `rmw` optional (off by default, cardinality).
**No `pid` and no `machine_id` on counters**: both live in `_info` series and are joined with `group_left`.
Endpoints sharing a label set (two publishers of one topic in one process, two processes with the same `comm`) are summed by the exporter.
Counters live with the endpoint, by design: `rmw_destroy_*` removes the entry, so a destroyed publisher's series disappears at the next scrape instead of lingering at its last value.
A client that is created, used once and destroyed (a one-shot `add_two_ints_client`) therefore leaves no series behind; the server side of the same call is the durable record.

| Metric | Type | Source |
|--------|------|--------|
| `ros2_rmw_publish_total` | counter | `rmw_publish`, `rmw_publish_loaned_message` |
| `ros2_rmw_publish_period_seconds` | histogram | inter-publish interval |
| `ros2_rmw_take_total` | counter | `rmw_take_with_info` with `taken == true` |
| `ros2_rmw_take_seq_gap_total`, `ros2_rmw_take_seq_lost_total` | counter | gaps in `rmw_message_info_t::publication_sequence_number` (where the RMW fills it) |
| `ros2_rmw_service_request_total{side}` / `_response_total{side}` | counter | `side=client`: `rmw_send_request` / `rmw_take_response`; `side=server`: `rmw_take_request` / `rmw_send_response` |
| `ros2_rmw_action_request_total{action,call,side}` / `_response_total{action,call,side}` | counter | the same calls on the three services of an action (`call`: `send_goal`, `cancel_goal`, `get_result`) |
| `ros2_rmw_action_goal_total{action,side,accepted}` | counter | `accepted` of the send_goal response |
| `ros2_rmw_action_result_total{action,side,status}` | counter | `status` of the get_result response |
| `ros2_rmw_action_goal_duration_seconds{action,side}` | histogram | goal request to result response (§4.5) |
| `ros2_rmw_action_feedback_total{action,side}`, `ros2_rmw_action_status_total{action,side}` | counter | publishes (server) and takes (client) of the two topics of an action |
| `ros2_udp_rcvbuf_drop_total{port,comm}` | counter | `tp_btf/udp_fail_queue_rcv_skb`, keyed by local port |
| `ros2_topic_expected_hz{topic}` | gauge | from `expectations.yaml`; no `host` |
| `ros2_topic_expected_takers{topic}` | gauge | optional: hosts expected to take the topic |
| `ros2_process_info{comm,pid,domain_id,rmw,container,localhost_only}` | gauge (=1) | per process |
| `ros2ebpf_host_info{host,machine_id,distro,arch,kernel,shim_path,offset_table,exporter_mode}` | gauge (=1) | per host |
| `ros2ebpf_probes_attached`, `ros2ebpf_probes_configured`, `ros2ebpf_map_entries{map}`, `ros2ebpf_name_read_failures_total`, `ros2ebpf_id_read_failures_total`, `ros2ebpf_events_dropped_total`, `ros2ebpf_map_full_total`, `ros2ebpf_environ_read_failures_total`, `ros2ebpf_identity_resolve_failures_total`, `ros2ebpf_unknown_rmw_processes`, `ros2ebpf_unresolved_endpoints`, `ros2ebpf_unnamed_endpoints`, `ros2ebpf_scrape_duration_seconds`, `ros2ebpf_map_abi`, `ros2ebpf_build_info` | gauge/counter | daemon + exporter self-health |

See `docs/metrics.md` for the full reference with PromQL examples.

## 8. Configuration

### 8.1 Daemon (per host)

```yaml
# /etc/ros2ebpf/config.yaml
host: ""                      # empty = kernel hostname
robot: ""                     # optional fallback; normally set by the collector's external label
shims:
  - path: /opt/ros/rolling/lib/librmw_implementation.so   # /opt/ros/<distro>/..., or the one of a source build
discover_shims: true          # also find shims used by containers through /proc/<pid>/maps
identity:
  read_environ: true          # needs CAP_SYS_PTRACE; otherwise domain_id="unknown"
  default_domain_id: 0
probes:
  publish: true
  take: true
  services: true
  seq_gap: [/lidar/points, /camera/image_raw]   # uretprobe seq tracking only here (or `all`)
  udp_drops: true
topics:
  exclude: [/parameter_events, /rosout]
histogram_buckets_seconds: [0.0095, 0.0098, 0.0102, 0.0105, 0.011, 0.0125, 0.0196, 0.0204, 0.0327, 0.034, 0.049, 0.051, 0.095, 0.098, 0.102, 0.105, 0.11, 0.125, 0.196, 0.204, 0.49, 0.51, 0.95, 0.98, 1.02, 1.05, 1.1, 1.25, 1.96, 2.04, 5]
action_duration_buckets_seconds: [0.01, 0.025, 0.05, 0.1, 0.25, 0.5, 1, 2.5, 5, 10, 30, 60, 120, 300, 600, 1800]   # goal request to result response
exporter:
  mode: inprocess             # inprocess | external
  listen: 0.0.0.0:9477
  rmw_label: false
control:
  socket: /run/ros2ebpf/control.sock
  http: ""                    # e.g. 0.0.0.0:9478 to allow remote `ros2 ebpf` without ssh
expectations_file: /etc/ros2ebpf/expectations.yaml
pin_root: /sys/fs/bpf/ros2ebpf
log_level: info
log_sink: auto                # auto | stderr | journal | both
```

```yaml
# /etc/ros2ebpf/expectations.yaml  (per robot: a property of the robot, not the host;
# served by one host, typically the one running the collector)
/lidar/points: 10
/odom: 50
/imu/data: {hz: 200, takers: 1}
```

### 8.2 Collector (per robot)

```yaml
# Grafana Alloy / prometheus agent on the robot's main computer (prometheus syntax shown)
scrape_configs:
  - job_name: ros2ebpf
    honor_labels: true
    static_configs:
      - targets: [main:9477, perception:9477, arm-controller:9477]
    # `host` comes from the exporter; do not relabel `instance` into `host`
remote_write:
  - url: https://central/api/v1/write
    external_labels:
      robot: amr-07
      site: osaka-dc1
```

### 8.3 Alert rules (fleet-wide)

Shipped as `deploy/prometheus/rules/ros2.yaml`; loaded by the central Prometheus.
The core rules:

```yaml
groups:
  - name: ros2ebpf
    rules:
      - alert: Ros2TopicRateLow
        expr: |
          sum by (robot, domain_id, topic) (rate(ros2_rmw_publish_total[30s]))
            < on (robot, topic) group_left () (0.8 * ros2_topic_expected_hz)
        for: 1m
        labels: {severity: warning}
      - alert: Ros2CrossHostLoss
        expr: |
          sum by (robot, domain_id, topic) (rate(ros2_rmw_take_total[1m]))
            < on (robot, domain_id, topic)
              (0.9 * sum by (robot, domain_id, topic) (rate(ros2_rmw_publish_total[1m]))
                 * on (robot, topic) group_left () ros2_topic_expected_takers)
        for: 2m
        labels: {severity: warning}
      - alert: Ros2SeqGaps
        expr: increase(ros2_rmw_take_seq_gap_total[5m]) > 0
        labels: {severity: info}
      - alert: Ros2ebpfHostDown
        expr: up{job="ros2ebpf"} == 0
        for: 2m
        labels: {severity: critical}
      - alert: Ros2ebpfRobotBlind
        expr: absent(up{job="ros2ebpf"})
        for: 5m
        labels: {severity: critical}
      - alert: Ros2ebpfProbesMissing
        expr: ros2ebpf_probes_attached < ros2ebpf_probes_configured
        for: 1m
        labels: {severity: critical}
      - alert: Ros2DomainShared
        expr: |
          count by (domain_id, topic) (group by (robot, domain_id, topic) (ros2_rmw_publish_total)) > 1
        for: 10m
        labels: {severity: info}
```

## 9. Deployment

The reference deployment lives in `deploy/` (Kubernetes, plus the Alloy collector configuration for a plain host).
It uses upstream images for Prometheus, Alertmanager, Grafana and Alloy without modification; only configuration is ours.
The full procedures, including the multi-host robot setup, are in `README.md` and `docs/deployment.md`.

### 9.1 Requirements on every probed host

- Linux ≥ 5.8 (`CAP_BPF`, ring buffer), BTF available (`/sys/kernel/btf/vmlinux`) for CO-RE and `tp_btf` tracepoints; the `ros2 ebpf doctor` verb checks this.
- bpffs mounted at `/sys/fs/bpf`.
- ROS 2 Jazzy, Lyrical or Rolling, binaries (`/opt/ros/<distro>`) or a source build; the offset table row of each distribution and architecture is checked against its `rmw` in CI (`ros2ebpf_daemon/offsets/gen.sh`), and a shim of a distribution without a row is refused.
- Capabilities for `ros2ebpfd`: `CAP_BPF`, `CAP_PERFMON`, `CAP_SYS_PTRACE` (identity), and `CAP_SYS_RESOURCE` if the map memlock limit is raised.
  Running as root is the simple alternative; never as a ROS user.

### 9.2 Bare-metal, on demand (the normal case on a robot)

The daemon is not a permanent service.
Probing costs a little on every `rmw_*` call (§10), and the use cases are investigative: something is wrong on the ROS 2 network, or on one robot, and an operator wants statistics for a while.
So the daemon is started and stopped by request, the way `ros2 daemon` is:

```
sudo apt install ros-<distro>-ros2ebpf-daemon                    # build farm package once released; or a colcon build
ros2 ebpf doctor                                                  # kernel, bpffs, shim, offsets
sudo editor /etc/ros2ebpf/config.yaml                             # robot name, shims, probes
ros2 ebpf start                                                   # detached, via sudo -n; log in ~/.ros/log/ros2ebpfd.log and in the journal
ros2 ebpf status
curl -s localhost:9477/metrics | grep ros2_rmw_publish_total | head
ros2 ebpf stop                                                    # when done; the pinned maps keep the counters
```

`ros2 ebpf start` spawns the binary in its own session, waits for the control socket and reports; the daemon chowns the socket to the user who ran sudo (or to the `ros2ebpf` group when it exists).
`ros2 ebpf stop` sends the `stop` RPC.
Pinned maps survive stop/start, so counters do not reset.

### 9.3 Kubernetes

`deploy/k8s/robot/`: a DaemonSet runs one `ros2ebpfd` per node (`hostPID`, `hostNetwork`), a per-robot Alloy Deployment scrapes them through `kubernetes_sd` and `remote_write`s to central.
`deploy/k8s/central/`: plain kustomize manifests (Prometheus StatefulSet with remote-write receiver, Alertmanager, Grafana) or values for `kube-prometheus-stack`.

### 9.4 Verifying an installation

1. `ros2 ebpf status` on each host: all configured probe families attached, offset table `<distro>/<arch>`, exporter mode `inprocess`, identity shows the expected `robot`.
2. `curl host:9477/metrics`: `ros2ebpf_host_info` present with correct `machine_id`; `ros2_process_info` lists the running nodes with non-`unknown` `domain_id`.
3. Central Prometheus: `up{job="ros2ebpf"}` is 1 for every host of every robot; the `Ros2ebpfProbesMissing` and `Ros2ebpfHostDown` alerts are inactive.
4. Grafana "ROS 2 fleet" dashboard shows publish rates per `(robot, host, topic)`; stop one talker and watch `Ros2TopicRateLow` fire for that robot within ~90 s.

## 10. Cost model

| | LTTng-UST | uprobe + BPF |
|---|---|---|
| per hit, enabled | ~0.1–0.3 µs, no kernel entry | ~0.3–2 µs, trap into kernel |
| disabled | one branch | nothing (instruction untouched) |
| aggregation | none; stream + post-process | in-kernel maps |
| always-on cost | event rate × consumer + I/O | event rate only, bounded |
| per-PID identity | n/a | one `/proc` read per process lifetime, off hot path |

At typical ROS rates (≤ 1 kHz per publisher) the probe cost is < 0.2 % of the period.
For very high-rate publishers, sample in the BPF program or count only at the subscription.
Cost is per host and does not grow with the number of hosts on the domain; series count does (hosts × processes × endpoints), controlled by `exclude` and the optional `rmw` label.

## 11. Known limitations / phase 2

1. **Intra-process comms**: `rmw_publish` is skipped when all subscribers are in-process.
   Needs the `rclcpp_intra_publish` tracepoint plus handle→name mapping from `rcl_publisher_init`, which requires the daemon to be running before the nodes start.
   Same mechanism gives node names as a label and the domain ID for processes that set it through init options.
2. **DDS-internal drops** (reliable reader history overflow) are invisible outside the vendor library; only `RMW_EVENT_MESSAGE_LOST` sees them, and only if the application created the event.
   Sequence gaps on take are the proxy.
3. **Sequence numbers** depend on the RMW populating `publication_sequence_number` (Fast DDS and Connext do; verify others), and the per-subscription tracker is exact only for single-publisher topics (two publishers interleave their sequences).
   In a mixed-vendor robot seq-gap coverage differs per host; `ros2_process_info{rmw}` says where it applies.
4. **Cross-host loss is a rate inequality, not a count**: no shared clock, so no per-message matching across hosts; the rules compare rates over the same window and need an expected taker count to be exact.
5. **Domain ID coverage**: resolved from the environment only (phase 2: `rcl_init`); unreadable processes report `unknown`.
6. **Mixed architectures**: x86_64 and aarch64 covered (LP64, arg0 in `rdi` / `x0`); the BPF object is built per arch and offsets verified per arch.
7. **Exporter sinks**: Prometheus text, and opt-in the topic statistics on a ROS topic (§5.1), which carry the mean period and the count of a window only: no minimum, maximum or standard deviation, no message age, and the process (`comm`) where rclcpp had the node name (item 1).
   OTLP push is the motivating case left for the external exporter mode.
8. Linux-only; `CAP_BPF` + `CAP_PERFMON` (+ `CAP_SYS_PTRACE` for identity); containerised nodes need the shim resolved through `/proc/<pid>/root`.
9. Offsets are ABI, not API; the offset table, each row checked in CI against the `rmw` of its distribution and architecture, and the runtime identifier check are the mitigation until a stable hook exists.
10. **Message sizes** (payload of a publish, a request, a response, the goal and result of an action) are not observable at the shim: rmw is handed a typed struct, and the serialized size only exists inside the vendor library.
    Getting it needs either a probe per RMW implementation on its serialization path, which gives up the one-probe-covers-all property of §4.2, or a size that rmw reports itself (§12).
    The bytes on the socket are not a substitute: one DDS participant multiplexes all its endpoints over a few sockets.
11. **Actions** (§4.5): a goal is timed only when it starts while the probes are attached and when the process that sent the goal requests the result; the duration ends with the result response, so it includes the wait for a result that is requested late.
    Goal ids, `accepted` and `status` are read at offset 0 of the action messages, the layout rosidl gives every action; unlike the rmw structs it is not checked in CI beyond the end-to-end test with one action type on rclcpp and rclpy.
    Lost requests and responses are a difference between the two sides, not a counter (same reason as item 4).

## 12. Implications for ROS 2 mainline

- The removal rationale ("tracepoint tooling covers it") holds for publish/take only if the tracepoints are consumable by something other than LTTng.
  Confirm whether the shipped `liblttng-ust` carries SDT notes (`readelf -n libtracetools.so | grep stapsdt`) so the ros2_tracing points double as USDT probes; otherwise uprobes on the `ros_trace_*` symbols.
- Items 1–2 and 5 above are the argument for a small, stable, client-library-independent hook in mainline: an `rcl`-level emission API (or an opt-in counter in the `rmw_implementation` shim) covering intra-process publishes, QoS events (`MESSAGE_LOST`, deadline missed) and the resolved domain ID / node name, which no out-of-process observer can reach today.
- Cross-host observability would be simpler if `rmw_message_info_t` guaranteed `publication_sequence_number` across vendors; today it is the only portable link between a publisher on one host and a taker on another.
- Item 10 (message sizes) is one more candidate for that hook: the serialized size of a message is known to every RMW implementation at publish, take, send and take of a request or response, and to nothing outside it.
- Everything in §4–§9 works against current Debian binaries without upstream changes.

## 13. Implementation notes (rev. 4)

Decisions taken while building the first version, where they refine rev. 3:

| Topic | rev. 3 said | Implemented | Why |
|---|---|---|---|
| Hot counters | `PERCPU_HASH` | one `HASH` per endpoint, atomic adds (`__sync_fetch_and_add`) | the interval histogram needs `last_ns` shared across CPUs anyway; at ROS rates the atomic is negligible and the exporter stays trivial |
| Tracepoints | `tracepoint/...` | `tp_btf/sched_process_exit`, `tp_btf/udp_fail_queue_rcv_skb` | plain tracepoints need tracefs, which containers do not have; `tp_btf` needs only BTF, and hands over `struct sock *` so the UDP probe works on kernels before and after the 6.11 tracepoint signature change |
| Shims | static list per host | static list **plus discovery**: `/proc/<pid>/maps` is scanned every 5 s for `librmw_implementation.so`, keyed by the mapped file's `dev:inode` (the real inode even through overlayfs), attached via `/proc/<pid>/root/<path>` | a daemon on the host (or in a `pid: host` container) then covers ROS processes in any container without configuration; verified against Rolling nodes in a container |
| Pin layout | `/sys/fs/bpf/ros2ebpf/<shim-id>/` | one map set under `/sys/fs/bpf/ros2ebpf/`, `config.abi` field checked at start; incompatible pins are recreated | maps are keyed by `(pid, handle)` so one set serves every shim; a per-shim split would only complicate the exporter |
| Process exit | BPF deletes keys | BPF pushes `EXIT_PID` to the ring buffer; the daemon sweeps the maps in user space; a 30 s GC sweeps dead pids as a safety net | BPF cannot iterate a hash map by a key prefix; user space can, off the hot path |
| Service metrics | `_request_total` / `_response_total` | same names with a `side` label (`client` / `server`) | both ends of a call are observable (`rmw_send_request` + `rmw_take_request`), and the server side is the durable record for short-lived clients |
| UDP drops | `{comm}` | keyed by local port in BPF; `{port, comm}` where `comm` is resolved from `/proc/net/udp{,6}` + `/proc/<pid>/fd` of known ROS pids at scrape time | the tracepoint fires in softirq context where `current` is not the socket owner |
| Control client | ssh `-W` to the socket | `ros2ebpf-ctl` (C, no ROS) speaks the line protocol; the CLI runs `ssh <host> ros2ebpf-ctl rpc` | also serves as the container readiness probe and as a scripting tool on hosts without ROS |
| Filters | hashed allow-list | hashed `name_filter` map with per-name flags (`EXCLUDE`, `SEQ_GAP`) looked up once at first sight and copied into the stats entry; `reload` re-flags existing entries | one lookup on the cold path, zero on the hot path |
| Defaults | — | `topics.exclude` defaults to `/parameter_events` and `/rosout`; an explicit empty list clears it | matches the documented behaviour even with a minimal config |
| ROS topic sink (#31) | a reader of the pinned maps next to the exporter, on `/ros2ebpf/statistics` | a node of the CLI package over the control protocol, `statistics_msgs/msg/MetricsMessage` on `/statistics`, opt-in (§5.1) | the standard message on the topic its consumers subscribe to; no ROS in the daemon or the exporter, no root for a DDS participant, and nothing runs unless asked for |
| Log sink (#19) | stderr | stderr **and the systemd journal** (`log_sink: auto`), written through the journal's native protocol: one datagram per record on `/run/systemd/journal/socket`, sent without blocking (a journald that is behind is waited for 100 ms at most), with `SYSLOG_IDENTIFIER=ros2ebpfd`, `PRIORITY`, `CODE_*` and `ROS2EBPF_COMPONENT` / `_HOST` / `_ROBOT` / `_VERSION` fields; a record the journal does not take goes to stderr and is counted | stderr is where the daemon runs and is lost with its container; the journal is on the host, indexed and rotated by journald, and queried with `journalctl` live or afterwards. No `libsystemd`: the protocol is a few lines of C, the image and the dependency list stay as they are, and a container needs one read-only bind mount. The epoll loop must not stall on a journald that does not read |
| Connections (#20) | one accepted connection at a time, served with blocking reads and writes (5 s timeouts) until it was closed | every connection (control socket, control HTTP, `/metrics`) is non-blocking and waits in one epoll set with its own input and output buffer (`server.c` of the exporter library); a protocol is a function from the bytes received to the bytes to send; a request or a response without progress for 5 s closes its connection, a control connection with nothing in flight stays, and beyond 64 connections the least recently active one makes room | the loop has one thread: a client that kept its control connection (`ros2 ebpf monitor` asks every 2 s on one connection) held it, and for as long as it ran no scrape was answered (`context deadline exceeded` in Prometheus), no other client, no ring buffer event, timer or signal was handled. Threads would need locks around the daemon state for what is a few hundred lines of event handling |
