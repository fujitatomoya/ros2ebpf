# Troubleshooting

Run `ros2 ebpf doctor` first: it checks the kernel, BTF, bpffs, the pid namespace, capabilities, the shim symbols, the daemon, the exporter and whether the daemon resolves process identity, one PASS / INFO / FAIL line each.
Then:

| Symptom | Cause / fix |
|---|---|
| `failed to load BPF objects` / `libbpf: … BTF` | kernel without BTF or < 5.8; `ls /sys/kernel/btf/vmlinux` |
| `cannot create pin root /sys/fs/bpf/ros2ebpf` | bpffs not mounted: `sudo mount -t bpf bpf /sys/fs/bpf` |
| `attach … failed: Operation not permitted` | missing `CAP_BPF`/`CAP_PERFMON` (or `CAP_SYS_ADMIN` on < 5.8); container not privileged |
| `no librmw_implementation.so found yet` | no ROS process running and no `shims:` entry; harmless, discovery keeps scanning |
| no `ros2_*` series for processes on the host or in other containers, `ros2ebpf_map_entries{map="endpoints"}` stays 0 while the shim is attached | the daemon is not in the host pid namespace: it counts the processes of its own pid namespace and its descendants (the probes skip every other one); start the container with `--pid host` (the DaemonSet sets `hostPID: true`). When the host's own pid namespace is a nested one (a WSL2 distro, a kind node), that covers the distro or node and the containers or pods in it, and not what runs outside (another WSL2 distro, another kind node, the machine under them) |
| no `ros2_*` series at all, while `ros2ebpf_map_entries{map="endpoints"}` > 0, `map="processes"` is 0 and `ros2ebpf_identity_resolve_failures_total` grows | the daemon cannot resolve the pids of its own namespace through `/proc`: `/proc` is not the one of that namespace (a bind-mounted host `/proc`), or a ros2ebpfd older than the pid namespace fix (#21) outside the initial pid namespace |
| `domain_id="unknown"` | `/proc/<pid>/environ` unreadable: add `CAP_SYS_PTRACE`, or the process runs in a different user namespace |
| `ros2ebpf_name_read_failures_total` grows, `ros2ebpf_unknown_rmw_processes > 0` | struct offsets differ from the table: this installation is older or newer than the row of its distribution in `ros2ebpf_daemon/src/offsets.c` (or a source build of another distribution than Rolling, with another layout); run `ros2ebpf_daemon/offsets/gen.sh <prefix>` and update the row ([offsets/README.md](../ros2ebpf_daemon/offsets/README.md)) |
| `shim … ROS 2 humble on x86_64 is not supported (supported: jazzy, lyrical, rolling, …)` | the offset table has no row for that distribution; a shim under `/opt/ros/<that distro>/` is skipped |
| `shim … has different struct offsets than the active table …; mixed layouts on one host are not supported` | two distributions whose rows differ run on one host: the daemon probes the first one it found (none do today, all rows are equal) |
| `shim …: FAIL (open: No such file or directory)` | the `shims:` path in `/etc/ros2ebpf/config.yaml` does not exist in the daemon's mount namespace; for a source build it is `<workspace>/install/rmw_implementation/lib/librmw_implementation.so` as seen from inside the container |
| `shim … is not a usable librmw_implementation.so: missing …` | wrong path (vendor library instead of the shim?) |
| `ros2 ebpf status`: `cannot connect … Permission denied` | add your user to group `ros2ebpf`, or use `sudo` ([cli.md](cli.md#start-and-privileges)) |
| Prometheus: `Error scraping target: Get "http://…:9477/metrics": context deadline exceeded` while `ros2 ebpf monitor` or `ros2 ebpf top` runs (or a `ros2ebpf-ctl rpc` session stays open); `ros2 ebpf status` from another terminal hangs meanwhile | a ros2ebpfd from before the fix of #20: its loop served one control connection until the client closed it, and the monitor keeps its connection open, so nothing else was answered (scrapes, other clients, the health check of the container) for as long as it ran; update the daemon. On such a daemon the scrapes come back when the monitor is quit |
| `ros2 ebpf monitor --interval 5` (or more) shows `unreachable` every other interval | same daemon, same cause: it closed a control connection that was silent for 5 s; a daemon with the fix of #20 keeps it |
| `pinned maps have ABI N … recreating` | upgrade changed the map layout; counters reset once |
| `ros2ebpf-exporter`: `the maps belong to a ros2ebpfd of another version` | the exporter and the daemon have different map ABIs: install the same version of both (`ros2ebpfd --version` and `ros2ebpf-exporter --version` print the map ABI, the daemon also exports it as `ros2ebpf_map_abi`) |
| counters for a one-shot client never appear | endpoint counters are deleted with the endpoint; look at the server side (`side="server"`) |
| many `pid … exited: removed 0 endpoints` | normal: `rmw_destroy_*` already removed them at clean shutdown |
| a node started before the daemon shows nothing | it is counted from its next `rmw_*` call: the uprobe lives on the library's inode, not on a process; a node that only publishes intra-process never calls `rmw_publish` |
| the daemon is gone and so is its log (container removed or crashed) | the log is also in the journal of the host when the container has `-v /run/systemd/journal:/run/systemd/journal:ro`: `journalctl -t ros2ebpfd -b` ([configuration.md](configuration.md#the-daemon-log-stderr-and-the-systemd-journal)) |
| `log: sink=auto -> stderr (no journal at /run/systemd/journal/socket: No such file or directory)` | no journal socket where the daemon runs: a container without the `/run/systemd/journal` mount, or a host without systemd; the log is on stderr only |
| `journalctl -t ros2ebpfd` shows nothing | `ros2 ebpf status -v`: the `log:` line says where the log goes; reading the journal needs root or the `systemd-journal` / `adm` group; `log_sink: stderr` turns the journal off |

Debug logging: `ros2 ebpf config set log_level debug` (or `--log-level debug` in the foreground).
The log of the daemon: `~/.ros/log/ros2ebpfd.log` after `ros2 ebpf start`, and `journalctl -t ros2ebpfd` on a host with systemd (`-p warning` for warnings and errors only, `-f` to follow).
The daemon's own health series (`ros2ebpf_probes_attached`, `ros2ebpf_*_failures_total`, …) are listed in [metrics.md](metrics.md), and the "ros2ebpf daemon health" Grafana dashboard plots them.
