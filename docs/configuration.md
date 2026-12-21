# Configuration

Three YAML files, all optional beyond the shim path.
`/etc/ros2ebpf/config.yaml` is read by the daemon and belongs to one host.
`/etc/ros2ebpf/expectations.yaml` describes expected rates and belongs to one robot.
`/etc/ros2ebpf/fleet.yaml` lists the hosts of each robot and is read by the `ros2 ebpf` CLI only.

## `/etc/ros2ebpf/config.yaml` (per host)

The annotated reference is [ros2ebpf_daemon/config/config.example.yaml](../ros2ebpf_daemon/config/config.example.yaml); the colcon build installs it as `install/ros2ebpf_daemon/etc/ros2ebpf/config.example.yaml`.
Keys marked *restart* are read at start only; everything else is applied by `ros2 ebpf reload` (or SIGHUP).

The one key without a usable default is the shim path: the `librmw_implementation.so` the daemon probes.
For the binaries of a distribution it is `/opt/ros/<distro>/lib/librmw_implementation.so` (`jazzy`, `lyrical` or `rolling`), for a source build `<workspace>/install/rmw_implementation/lib/librmw_implementation.so`, as seen from where the daemon runs.
The directory under `/opt/ros/` names the distribution, and with it the row of the offset table; a shim outside `/opt/ros/` is taken for Rolling, and a shim under `/opt/ros/<a distro without a row>/` is refused.
Leave `discover_shims: true` (the default) and ROS processes in other containers are found too.
Set `robot:` only if you do not run a collector that adds the `robot` label ([deployment.md](deployment.md)).

| Key | Default | Meaning |
|---|---|---|
| `host` | kernel hostname | `host` label on every series (*restart*; env `ROS2EBPF_HOST` also works) |
| `robot` | `""` | fallback `robot` label; normally the collector adds it (env `ROS2EBPF_ROBOT`) |
| `shims[].path` | — | `librmw_implementation.so` to probe (*restart*): `/opt/ros/<distro>/lib/…` or the one of a source build; `arch` optional (`uname -m`) |
| `discover_shims` | `true` | scan `/proc/<pid>/maps` every 5 s for shims in containers |
| `identity.read_environ` | `true` | read `ROS_DOMAIN_ID`, `RMW_IMPLEMENTATION`, `ROS_LOCALHOST_ONLY`; needs `CAP_SYS_PTRACE` |
| `identity.default_domain_id` | `0` | when the variable is unset |
| `probes.publish/take/services/udp_drops` | `true` | probe families |
| `probes.seq_gap` | `[]` | topics with sequence-gap tracking on take, or `all` |
| `topics.exclude` | `[/parameter_events, /rosout]` | never counted (an explicit `[]` clears the default) |
| `histogram_buckets_seconds` | 0.95, 0.98, 1.02, 1.05, 1.1, 1.25 × 10 ms, 100 ms and 1 s; ±2 % around 20, 33.3, 50, 200, 500 ms and 2 s; 5 s (31 bounds) | inter-publish interval histogram, ≤ 31 bounds; for a topic with another rate, replace some with bounds around its period. Changing the bounds (reload or restart) restarts the histograms of every endpoint from zero: the old counts belong to the old bounds. The other counters go on. |
| `action_duration_buckets_seconds` | 0.01, 0.025, 0.05, 0.1, 0.25, 0.5, 1, 2.5, 5, 10, 30, 60, 120, 300, 600, 1800 (16 bounds) | bounds of `ros2_rmw_action_goal_duration_seconds` (goal request to result response of an action), ≤ 31 bounds; put them around the durations of your actions. Changing them restarts the goal duration histograms from zero, the publish histograms and the other counters go on. |
| `exporter.mode` | `inprocess` | `external` disables the built-in `/metrics`; run `ros2ebpf-exporter` (*restart*) |
| `exporter.listen` | `0.0.0.0:9477` | (*restart*) |
| `exporter.rmw_label` | `false` | add `rmw="…"` to endpoint series |
| `control.socket` | `/run/ros2ebpf/control.sock` | (*restart*) |
| `control.http` | `""` | e.g. `0.0.0.0:9478`: unauthenticated JSON-RPC over HTTP for `ros2 ebpf --host h:9478` (*restart*) |
| `expectations_file` | `/etc/ros2ebpf/expectations.yaml` | exported as `ros2_topic_expected_*` if present |
| `pin_root` | `/sys/fs/bpf/ros2ebpf` | (*restart*) |
| `log_level` | `info` | `error`, `warn`, `info`, `debug` |
| `log_sink` | `auto` | where the log goes: `auto`, `stderr`, `journal`, `both` ([below](#the-daemon-log-stderr-and-the-systemd-journal)) |
| `topic_statistics.enabled` | `false` | publish the topic statistics as `statistics_msgs/msg/MetricsMessage` ([below](#topic-statistics-on-a-ros-topic-opt-in)); the publisher node is started by `ros2 ebpf start` |
| `topic_statistics.topic` | `/statistics` | the topic they are published on |
| `topic_statistics.publish_period_seconds` | `10` | one window and one round of messages, at least 0.1 |
| `topic_statistics.topics` | `[]` | only these topics, by the name rmw sees; `[]` is every topic the daemon counts |
| `topic_statistics.source_name` | `[host, comm, topic]` | fields of `measurement_source_name`, joined by `:`: `host`, `robot`, `domain_id`, `comm`, `pid`, `topic`; `topic` is required. Endpoints with the same name are one message per window |

`ros2 ebpf config show | get KEY | set KEY VALUE | keys` edits this file with validation and reloads the daemon ([cli.md](cli.md#day-2-operations)).

### The daemon log: stderr and the systemd journal

The daemon writes its log to stderr, to the systemd journal, or to both.
stderr is the file of `ros2 ebpf start` (`~/.ros/log/ros2ebpfd.log`), the terminal of a daemon in the foreground, or the log of its container: it is where the daemon runs, and a container that is removed takes it along.
The journal is on the host, stored, indexed and rotated by `systemd-journald` (`SystemMaxUse=`, `MaxRetentionSec=` in `journald.conf`), so the log of a daemon whose container crashed or was removed is still there, and `journalctl` queries it live or afterwards.

| `log_sink` | The log goes to |
|---|---|
| `auto` (default) | stderr, and the journal as well when its socket `/run/systemd/journal/socket` is there; the journal alone when stderr is the journal already (a systemd unit, which sets `$JOURNAL_STREAM`), so that no line is stored twice |
| `stderr` | stderr only |
| `journal` | the journal only |
| `both` | stderr and the journal, under a systemd unit too |

The log always goes somewhere.
When the journal is asked for and its socket cannot be reached, the daemon logs to stderr and says why at start (`log: sink=journal -> stderr: cannot reach the journal at …`).
A record that journald does not take later (journald stopped, or not reading) is written to stderr instead and counted: `log.journal_dropped` in `ros2 ebpf status --format json`, and a note in the `log:` line of `ros2 ebpf status -v`.
The daemon waits for a journald that is behind (a burst of lines at `log_level: debug`) for 100 ms at most, and then not again for a second or two: the journal cannot stall it.
`log_sink` is applied by `ros2 ebpf reload`, like `log_level`.
Until the config file is read the sink is `auto`, so what is wrong with the file is in the journal too.

A daemon in a container reaches the journal of its host through the socket directory: add `-v /run/systemd/journal:/run/systemd/journal:ro` to `docker run` (the DaemonSet of `deploy/k8s/robot/` mounts it).
Nothing else is needed: the daemon speaks the journal protocol itself, there is no `libsystemd` or `journald` in the image.
Without the mount, or on a host without systemd, `auto` is stderr only.

Every record carries fields that the journal indexes:

| Field | Value | Query |
|---|---|---|
| `SYSLOG_IDENTIFIER` | `ros2ebpfd` | `journalctl -t ros2ebpfd` |
| `PRIORITY` | `3` error, `4` warning, `6` info, `7` debug | `-p warning` (warnings and errors) |
| `ROS2EBPF_COMPONENT` | the part of the daemon: `main`, `config`, `probes`, `identity`, `control`, or `libbpf` for what libbpf and the BPF verifier say | `ROS2EBPF_COMPONENT=libbpf` |
| `ROS2EBPF_HOST` | the `host` label of the metrics of this daemon | `ROS2EBPF_HOST=main` |
| `ROS2EBPF_ROBOT` | `robot` of the config, when set | `ROS2EBPF_ROBOT=amr-07` |
| `ROS2EBPF_VERSION` | version of the daemon | |
| `CODE_FILE`, `CODE_LINE`, `CODE_FUNC` | where in the source the line comes from | |
| `_PID`, `_COMM`, `_EXE`, `_BOOT_ID`, `_HOSTNAME`, `_SYSTEMD_UNIT`, … | added by journald for every record; the unit of a daemon in a Docker container is `docker-<container id>.scope` | `_PID=1234`, `-b` (this boot) |

```bash
journalctl -t ros2ebpfd -f                                  # follow, live
journalctl -t ros2ebpfd -b -p warning                       # warnings and errors since boot
journalctl -t ros2ebpfd --since "1 hour ago" ROS2EBPF_COMPONENT=probes
journalctl -t ros2ebpfd -o verbose -n 1                     # one record with every field
journalctl -t ros2ebpfd -o json | jq -r '[.ROS2EBPF_COMPONENT, .MESSAGE] | @tsv'
journalctl -F ROS2EBPF_COMPONENT                            # the values a field has taken
```

`MESSAGE` is the line without the timestamp and the level letter that stderr has: the journal keeps its own time and `PRIORITY`.
Reading the journal needs root or the `systemd-journal` (or `adm`) group.
Only the daemon logs to the journal: `ros2ebpf-exporter` and `ros2ebpf-ctl` are commands and write to their stderr.

### Topic statistics on a ROS topic (opt-in)

The statistics leave a host as Prometheus series.
For tools that read the interface of the topic statistics rclcpp had, they can also be published as `statistics_msgs/msg/MetricsMessage` on `/statistics`: the period of the messages of every publisher and subscription, per window ([metrics.md](metrics.md#topic-statistics-on-a-ros-topic) describes the messages).
This is off unless `topic_statistics.enabled` is true: it is not what most installations need, and one topic with a message per endpoint and period grows with the system.

```yaml
topic_statistics:
  enabled: true
  publish_period_seconds: 10
  topics: [/scan, /odom]            # optional: only these
```

`ros2ebpfd` is not a ROS node and does not become one.
The messages are published by a node of the `ros2ebpf` package, `topic_statistics`, which reads the daemon over the control socket once per period:

- `ros2 ebpf start` starts the node, detached, when `enabled` is true, and says so; next to a daemon that is running already too, so `ros2 ebpf config set topic_statistics.enabled true` followed by `ros2 ebpf start` is enough.
- The node runs as the user of `ros2 ebpf start`, with that shell's environment: `ROS_DOMAIN_ID` is the domain it publishes in and reports the endpoints of, `RMW_IMPLEMENTATION` its middleware.
  Its log is next to the daemon's (`~/.ros/log/ros2ebpf_topic_statistics.log`).
- It ends with its daemon (`ros2 ebpf stop` waits for it), and at its next period after a reload that sets `enabled` to false.
  The other keys are applied at the next period after a reload.
- There is one node per daemon: a second one says so and ends.
- `ros2 ebpf status -v` shows the settings and whether the node runs.

Where the daemon was not started by `ros2 ebpf start` (in the foreground, or the image of the DaemonSet, which has no ROS), run the node from any ROS 2 environment that reaches the daemon:

```bash
ros2 run ros2ebpf topic_statistics                       # the daemon of this host, /run/ros2ebpf/control.sock
ros2 run ros2ebpf topic_statistics --socket /path/to/control.sock
ros2 run ros2ebpf topic_statistics --host main:9478      # control.http of another host (or user@host through ssh)
```

It takes everything from the configuration of the daemon it talks to, and refuses to run while `enabled` is false there.

## `/etc/ros2ebpf/expectations.yaml` (per robot)

```yaml
/odom: 50                                 # expected publish rate, Hz
/lidar/points: {hz: 10, takers: 2}        # takers: endpoints expected to take it (cross-host loss rule)
/imu/data:
  hz: 200
  takers: 1
```

A property of the robot, not the host: serve it from one host of the robot (the one running the collector) and leave `expectations_file` pointing at a missing file on the others.
`ros2 ebpf expectations capture --duration 60 --takers` writes a starting point from observed rates.
The alert rules in `deploy/prometheus/rules/ros2.yaml` compare `ros2_topic_expected_hz` and `ros2_topic_expected_takers` with the observed rates ([metrics.md](metrics.md)).

## `/etc/ros2ebpf/fleet.yaml` (CLI only)

```yaml
robots:
  amr-07:
    hosts:
      - main                                                      # ssh target
      - {name: perception, address: 192.168.7.12, transport: http, port: 9478}
      - {name: arm, address: ops@arm.local, transport: ssh}
```

`ros2 ebpf status --robot amr-07` then prints one row per host; `--fleet-file` selects another file.
The transports are those of `--host` ([cli.md](cli.md#global-options)).
