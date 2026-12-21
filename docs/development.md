# Development

## Build

All four packages are ROS 2 packages built with colcon: `ros2ebpf_exporter`, `ros2ebpf_daemon` and `ros2ebpf_interfaces` are `ament_cmake`, `ros2ebpf` is `ament_python`.
The daemon and exporter use ament only at build time: nothing from ROS is needed where they run.

One branch, `rolling`, serves ROS 2 **Jazzy**, **Lyrical** and **Rolling** (#24, [Distributions](#distributions) below): a row per distribution and architecture in the offset table, the same CI script once per distribution, one build procedure.
Development happens against a Rolling source build on Ubuntu 26.04, in a container.

The build procedure is the [README demo](../README.md#demo-talker-listener-and-a-service): start the development container (`--privileged --pid host --network host`, the workspace mounted), build mainline and the ros2ebpf packages.
The repository is cloned into `src/` of that workspace; it is a colcon workspace by itself too (`build/`, `install/`, `log/` are git-ignored) when the Rolling install is sourced from elsewhere.
What development adds, in the same container:

```bash
apt install -y python3-pytest python3-flake8
colcon test --merge-install --packages-select ros2ebpf_exporter ros2ebpf_daemon ros2ebpf_interfaces ros2ebpf
colcon test-result --verbose
(cd src/ros2ebpf/ros2ebpf && python3 -m flake8 --select=E,W,F --extend-ignore=W503 --max-line-length=120 ros2ebpf test)
sh src/ros2ebpf/ros2ebpf_daemon/offsets/gen.sh install     # the offset row of this Rolling build; must equal the rolling one in src/offsets.c
```

Everything CI does, unattended, in a throwaway container of the same image (nothing but the clone on the host; privileged for the BPF programs, host pid namespace for the daemon):

```bash
docker run --rm --privileged --pid host -v "$PWD":/src:ro -w /src tomoyafujita/ros2dev:rolling ./scripts/github_workflows.sh
```

`scripts/github_workflows.sh` imports `ros2.repos` of mainline and builds `rmw`, `rmw_implementation`, `ros2cli` and `demo_nodes_cpp` with everything they need plus the ros2ebpf packages, as in the README demo's build step.
It then runs the unit tests and flake8, checks the offset table in `ros2ebpf_daemon/src/offsets.c` against the mainline `rmw` headers (`offsets/gen.sh`), starts the daemon on the kernel with its uprobes attached to the mainline-built `librmw_implementation.so` (all probe links must attach and the `rolling/<arch>` offset table must be in use), drives it with `ros2 ebpf start` / `stop` on the mainline ros2cli, and runs the end-to-end test with the mainline demo nodes (docs/testing.md).

The same script against a released distribution, `ROS2EBPF_CI_DISTRO=jazzy` or `lyrical`, in the official image of that distribution:

```bash
docker run --rm --privileged --pid host -v "$PWD":/src:ro -w /src -e ROS2EBPF_CI_DISTRO=jazzy --entrypoint "" ros:jazzy-ros-base ./scripts/github_workflows.sh
```

Nothing of ROS is built then: the dependencies of the ros2ebpf packages come from the binaries of the distribution with `rosdep`, the demo nodes with `apt`, and the shim is `/opt/ros/<distro>/lib/librmw_implementation.so`.
It takes a few minutes instead of the source build's ten or more.
Uprobes belong to a file and not to a container: on a machine where other containers of the same `ros:<distro>` image run ROS processes, those map the same `librmw_implementation.so` of the image layer and are probed and counted by this run too.
The nodes of a run discover each other in their container only (`ROS_AUTOMATIC_DISCOVERY_RANGE=LOCALHOST`, set by the script), so runs for several distributions side by side on one machine do not find each other's nodes.

Build options (`--cmake-args`): `-DBUILD_TESTING=OFF` skips the unit tests, `-DBPF_TARGET_ARCH=arm64` cross-compiles the BPF objects.
The C tests are registered with `ament_add_test`, so `colcon test-result` sees them like any other ROS package's tests.
`--merge-install` gives one prefix (`install/bin`, `install/etc/ros2ebpf`) that the tutorials, the CI script and the container images rely on; without it every package gets its own prefix under `install/<pkg>/`.
`libbpf-dev` and `bpftool` have no rosdep key yet (see Releasing below), so `rosdep install` needs `--skip-keys "libbpf-dev bpftool"` and they are installed by hand.
On Ubuntu 24.04 (Jazzy) there is no `bpftool` package: `linux-tools-generic` has the binary, under `/usr/lib/linux-tools*/`, and `bpftool` on `PATH` is a wrapper that only runs the one of the running kernel, which a container does not have.
CMake takes the first one that runs (`-DBPFTOOL=<path>` overrides it).

Cross build for aarch64: `-DBPF_TARGET_ARCH=arm64` for the BPF objects plus a normal CMake toolchain file for the user-space parts; `docker buildx build --platform linux/arm64 -f docker/Dockerfile .` is the simplest route.

## Layout and responsibilities

```
ros2ebpf_exporter/include/ros2ebpf/maps.h   map contract: structs, map names, ABI number, name hash
ros2ebpf_exporter/include/ros2ebpf/exporter.h public API: maps_open, snapshot_read, render, server, http
ros2ebpf_exporter/src/maps_reader.c         bpf_obj_get + map iteration -> snapshot
ros2ebpf_exporter/src/render.c              snapshot -> Prometheus text (aggregation by label set)
ros2ebpf_exporter/src/server.c              non-blocking connections of a single-threaded loop (listeners, buffers, timeouts)
ros2ebpf_exporter/src/http.c                minimal GET /metrics responder (a request function of server.c)
ros2ebpf_exporter/src/exporter_main.c       standalone ros2ebpf-exporter (external mode)

ros2ebpf_daemon/bpf/rmw_probes.bpf.c        uprobes: publish, take, services (and the actions made of them), destroy; tp_btf sched_process_exit
ros2ebpf_daemon/bpf/udp_drops.bpf.c         tp_btf udp_fail_queue_rcv_skb
ros2ebpf_daemon/bpf/vmlinux_min.h           hand-maintained CO-RE subset of kernel types (x86 + arm64)
ros2ebpf_daemon/src/probes.c                skeletons, pin root, shim registry + discovery, attach/detach, filters
ros2ebpf_daemon/src/identity.c              /proc -> processes map, exit sweep, GC
ros2ebpf_daemon/src/control.c               JSON-RPC over unix socket / HTTP (request functions of server.c)
ros2ebpf_daemon/src/config.c                libyaml -> struct config
ros2ebpf_daemon/src/offsets.c               <distro>/<arch> -> struct offsets; ELF symbol check
ros2ebpf_daemon/src/udpmap.c                port -> pid/comm via /proc/net/udp + /proc/<pid>/fd
ros2ebpf_daemon/src/main.c                  epoll loop, RPC handlers, reload
ros2ebpf_daemon/src/ros2ebpf-ctl.c          thin control client

ros2ebpf/ros2ebpf/api/__init__.py           transports (unix/ssh/http), fleet.yaml, rate computation
ros2ebpf/ros2ebpf/verb/*.py                 one file per verb
ros2ebpf/ros2ebpf/topic_statistics.py       the opt-in node: snapshot differences -> statistics_msgs/msg/MetricsMessage
```

## The map contract

`maps.h` is included by BPF C, the daemon and the exporter, and is the only shared knowledge about the kernel data.
Rules:

- Any change to a struct layout, map name, key or value type bumps `ROS2EBPF_MAP_ABI`.
  The daemon compares it with `config.abi` of previously pinned maps at start and recreates them when different (counters reset once); an external exporter must do the same check (`ros2ebpf_maps_open()` does: it refuses maps of another key / value size or ABI before any lookup).
- Only fixed-width integers and char arrays; no libc types (the header is compiled with `clang -target bpf`).
- New fields go at the end of a struct; new maps get a `ROS2EBPF_MAP_*` name and are optional for the reader when they belong to an optional probe family (like `udp_drops`).
- Maps that only the programs use (`take_args`, `send_args`, and `goals` / `result_reqs` of the actions) are not pinned and not part of the contract: they live as long as the daemon.

## Adding a probe

1. Add the program to `rmw_probes.bpf.c` with `SEC("uprobe/<symbol>")` (or `uretprobe/`) using `BPF_UPROBE(...)`; reuse `lookup_or_create()` so first-sight, filters and pid announcement stay consistent.
   Keep the hot path to one map lookup and atomic adds.
2. Add a row to `prog_defs[]` in `probes.c` (family, program name, symbol, retprobe flag).
   Link counting and `status` follow automatically.
3. If the symbol belongs to a new family, extend `enum family`, `family_names[]`, the config keys and the CLI's `FAMILIES`.
4. Export it in `render.c` and document it in `docs/metrics.md`; extend `test_render.c`.
5. Add the symbol to `required_syms[]` in `offsets.c` and `REQUIRED_SYMBOLS` in `doctor.py` if the daemon cannot work without it.

Sanity-check the verifier output with `--log-level debug` (libbpf debug logs are forwarded).

## Struct offsets

See `ros2ebpf_daemon/offsets/README.md`.
The runtime check is the `implementation_identifier` read from offset 0: if it does not start with `rmw_`, the row is wrong for that binary and `ros2ebpf_unknown_rmw_processes` says so.

## Distributions

One branch, `rolling`, serves every supported ROS 2 distribution: Jazzy, Lyrical and Rolling (#24).
There is no branch per distribution and nothing is backported: a fix on `rolling` is a fix for all of them, and the packages of every distribution are released from the same tag.

What makes one branch enough:

- The daemon and the exporter link nothing of ROS.
  All they know about a distribution is four struct offsets of `rmw` and the symbols `librmw_implementation.so` exports, and the offsets are data: a row per distribution and architecture in `ros2ebpf_daemon/src/offsets.c`.
  The rows are identical today, on x86_64 and aarch64 (and the Humble binaries give the same values).
- The pinned maps carry no `rmw` type.
  The programs read the offsets from the `config` map, so `maps.h` and `ROS2EBPF_MAP_ABI` are the same for every distribution, and a daemon built on one platform reads the processes of every distribution.
- What the programs know about the messages of an action is the layout rosidl gives every action (`goal_id` first in the requests, `accepted` and `status` first in the responses), in every distribution.
- The CLI uses the extension points of `ros2cli` (a command, its verbs).
  Its opt-in `topic_statistics` node is the one part that uses the ROS API, `rclpy` and `statistics_msgs`, and only what all of these distributions have.
- The same source builds with the toolchain of each platform: Ubuntu 24.04 for Jazzy (clang 18, libbpf 1.3) and Ubuntu 26.04 for Lyrical and Rolling.

CI holds this on every commit: the script runs once per distribution, and a row that no longer matches the `rmw` headers of its distribution fails the build (`check_rmw_offsets`).

One daemon probes the shims of several distributions at the same time, a Jazzy container next to a Lyrical one on a host, as long as their rows are equal.
That is the deployment of the DaemonSet image, and a branch per distribution could not do it.

When a distribution differs one day:

- A struct layout: change the row of that distribution.
  One daemon then no longer probes that distribution next to the others on one host (`register_shim` refuses a second layout, the offsets are one set in the `config` map); offsets per shim would lift that.
- A symbol, an argument order, a build dependency: a condition in the code or in CMake, as for `bpftool` on Ubuntu 24.04.
- A branch for a distribution is the last resort, for a difference the same source cannot carry.
  It costs a backport of every change, and the daemon of that branch only serves that distribution.

Adding a distribution: its rows in `src/offsets.c` (`offsets/gen.sh` prints them), `SUPPORTED_DISTROS` in `ros2ebpf/ros2ebpf/verb/doctor.py`, the `case` of `ROS2EBPF_CI_DISTRO` in `scripts/github_workflows.sh`, the matrix of the `released` job in `.github/workflows/ci.yaml`, and the lists in `test_config.c` and `test_verbs.py`.
Removing one at its end of life is the reverse.
A source build is taken for Rolling whatever it is a build of (a shim that is not under `/opt/ros/<distro>/` does not name its distribution): harmless while the rows are equal.

## Control protocol

`ros2ebpf_interfaces/README.md` lists the methods; the JSON schemas there are the contract.
New methods are added to `handle_rpc()` in `main.c`, to the schema, and get a verb (or an option of one) in the CLI.

## Releasing

The packages are source packages; binaries come from the ROS build farm (bloom release, then `ros-<distro>-ros2ebpf-*` under `/opt/ros/<distro>`) like for any ROS 2 package, and nothing is packaged in this repository.
Every distribution is released from the same branch and the same tag: one bloom release track per distribution (`jazzy`, `lyrical`, `rolling`), each with `rolling` as its upstream development branch, and `rolling` as the `source` version of every `distribution.yaml` entry.
Prerequisite: rosdep keys for `libbpf-dev` and `bpftool` (a `ros/rosdistro` pull request); until they exist `rosdep install` needs `--skip-keys "libbpf-dev bpftool"`.
The `bpftool` key has to resolve to `linux-tools-generic` on Ubuntu 24.04, where `bpftool` is not a package (Build above).
The daemon links the exporter library statically and installs the example configs to `etc/ros2ebpf/`; it reads `/etc/ros2ebpf/config.yaml` by default.
There is no service file: the daemon is started on request with `ros2 ebpf start` ([cli.md](cli.md#start-and-privileges)) or as the Kubernetes DaemonSet.

`docker/Dockerfile` is the one container image: `ros2ebpfd` + exporter + `ros2ebpf-ctl` on Ubuntu 26.04, built from Rolling binaries, for the Kubernetes DaemonSet under `deploy/k8s/robot/`.
Nothing of ROS is in it, and it probes the processes of every supported distribution.
Everything else runs in the development container (the README demo).

## Deploy sources of truth

`deploy/prometheus/` and `deploy/grafana/` are the sources; `deploy/k8s/sync.sh` copies them into `deploy/k8s/central/kustomize/plain/files/` (kustomize cannot read outside its directory) and regenerates `deploy/k8s/central/helm/prometheusrule-ros2.yaml`.
Run it after editing rules or dashboards and commit the result; the `deploy-lint` CI job runs it and fails on a stale copy, then validates everything with promtool, amtool, kustomize and `alloy fmt` (`deploy/alloy/config.alloy`).

## Documentation

Markdown prose is written one sentence per line (#11): wrapped lines are joined, every sentence gets its own line, and lists, tables and code blocks keep their structure.
Diffs then show the sentence that changed instead of a rewrapped paragraph.

The overview slide deck is [overview.md](overview.md), a [Marp](https://marp.app/) presentation, committed together with its rendered `overview.html` and `overview.pdf`.
After editing it, render both from the repository root and commit all three files:

```bash
marp() { docker run --rm --init -v "$PWD/docs:/home/marp/app" -e MARP_USER="$(id -u):$(id -g)" marpteam/marp-cli:latest "$@"; }
marp overview.md --html -o overview.html
marp overview.md --html --allow-local-files --pdf -o overview.pdf
```

The HTML loads `docs/images/` by relative path, so it is opened from a checkout, or through `raw.githack.com` as the link of the README does.

## Branches

`rolling` is the default and development branch; pull requests target it.
`main` is a read-only mirror of `rolling` (`.github/workflows/mirror-rolling-to-main.yaml` force-pushes it on every push to `rolling`, as the ROS 2 core repositories do), so `main` is never pushed to directly.
There are no release branches: every supported distribution is served and released from `rolling` ([Distributions](#distributions)).

## CI

`.github/workflows/ci.yaml`, the same script once per distribution:

- `rolling`: `scripts/github_workflows.sh` inside the `tomoyafujita/ros2dev:rolling` container (privileged): Rolling source build of `rmw` / `rmw_implementation` / `ros2cli` / `statistics_msgs` / `demo_nodes_cpp`, `colcon build` + `colcon test` of all packages, flake8, offset table vs. mainline `rmw`, the daemon probing the mainline `librmw_implementation.so` (BPF verifier, all links attached), `ros2 ebpf` on mainline ros2cli, and the end-to-end test with the mainline demo nodes.
  The workflow file only calls the script, so CI changes are script changes that run identically with the `docker run` above.
- `arm64`: the same script on an aarch64 runner (`ubuntu-24.04-arm`), so the BPF objects go through the arm64 verifier, the uprobes attach to an arm64 `librmw_implementation.so`, the `aarch64` rows are checked against mainline `rmw`, and the end-to-end test runs on aarch64.
  `ros2dev` is amd64 only, so the job runs in `ros:rolling-ros-base` (vcs, colcon, rosdep, compilers) with `ROS2EBPF_CI_ROSDEP=1`: the script installs the build dependencies of the packages it builds with `rosdep` before the build.
  The runner kernel is Ubuntu 24.04's, as on the x86_64 runners.
- `released`: the same script with `ROS2EBPF_CI_DISTRO`, a matrix of `jazzy` and `lyrical` on an x86_64 and on an aarch64 runner, in `ros:<distro>-ros-base`: the binaries of the distribution instead of a source build (Build above).
  The ros2ebpf packages build with the toolchain of the distribution's platform and their `package.xml` keys resolve with its `rosdep`, the rows of the distribution are checked against its `rmw` headers, the uprobes attach to `/opt/ros/<distro>/lib/librmw_implementation.so`, and the end-to-end test runs its demo nodes.
- `deploy-lint`: `deploy/k8s/sync.sh` must leave no diff, then validation of everything under `deploy/` (promtool on both Prometheus configs and the rules, amtool, kustomize, alloy fmt) and a build of the DaemonSet image (`docker/Dockerfile`).
