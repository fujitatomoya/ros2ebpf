# Struct offset table

`ros2ebpfd` reads three things out of process memory from inside the probe:

| What | Where | Why |
|---|---|---|
| `topic_name` / `service_name` | `rmw_publisher_t`, `rmw_subscription_t`, `rmw_client_t`, `rmw_service_t` (arg 0 of every `rmw_*` call) | the label on every series |
| `publication_sequence_number` | `rmw_message_info_t` (arg 3 of `rmw_take_with_info`) | sequence-gap detection |
| `request_id` (`writer_guid`, `sequence_number`) | `rmw_service_info_t` (arg 1 of `rmw_take_request` / `rmw_take_response`), `rmw_request_id_t` (arg 1 of `rmw_send_response`) | pairs the result response of an action with its result request (goal duration) |

These are ABI, not API.
One branch serves every supported distribution (#24, docs/development.md#distributions), so `src/offsets.c` has one row per distribution and architecture: `jazzy`, `lyrical` and `rolling`, each on `x86_64` and `aarch64`.
The values are the same in all of them today (and in the Humble binaries): the handles start with `implementation_identifier`, `data` and the name, and the sequence number and the request id follow two timestamps.
CI regenerates the values on every commit (`check_rmw_offsets` in `scripts/github_workflows.sh`) and fails when a row is stale: the `rolling` rows from the `rmw` headers of mainline head, the rows of a released distribution from its binaries.
Each job checks the row of its distribution on the runner's architecture: `rolling/x86_64` in the `rolling` job, `rolling/aarch64` in the `arm64` job, and the four `jazzy` and `lyrical` rows in the `released` jobs (docs/development.md#ci).
The daemon exports the row it uses as `ros2ebpf_host_info{offset_table="<distro>/<arch>"}`.
A shim under `/opt/ros/<distro>/` is of that distribution, and one anywhere else (the `install/` of a source build) is taken for Rolling; a shim under `/opt/ros/<a distro without a row>/` is refused.

A mismatch (an installation older or newer than its row) shows up as `ros2ebpf_name_read_failures_total` increasing and/or `ros2ebpf_unknown_rmw_processes > 0` (the identifier read from offset 0 does not start with `rmw_`).

## Updating a row

In the development container (the README demo), or on any machine with the installation and a C compiler:

```
./gen.sh /ws/install            # or /opt/ros/<distro>
# distro=rolling arch=x86_64
pub.topic_name=16
...
# src/offsets.c row:
    { "rolling", "x86_64", 16, 16, 16, 16 },
```

Replace the row in `src/offsets.c` and rebuild.
The distribution of the row is the one of the path (`/opt/ros/<distro>`), or the second argument, `./gen.sh <prefix> jazzy`; `rolling` otherwise.
Without an aarch64 machine, `scripts/check_offsets_arch.sh aarch64` prints the aarch64 rows from the released binaries of every distribution in the table (needs docker and qemu binfmt: `docker run --privileged --rm tonistiigi/binfmt --install arm64`).
CI does not run it: the released Rolling binaries are one sync behind mainline, so after a layout change in mainline they differ from the row until the next sync, and the `rolling` rows follow mainline (the `arm64` job).
`gen.sh` needs the merged layout: `/opt/ros/<distro>`, or a workspace built with `--merge-install`.
