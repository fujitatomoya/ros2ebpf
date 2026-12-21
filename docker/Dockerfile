# ros2ebpfd image for the Kubernetes DaemonSet (deploy/k8s/robot): daemon + exporter + ros2ebpf-ctl, no ROS inside.
# Build from the repository root:  docker build -f docker/Dockerfile -t ros2ebpfd .
# The build stage needs ament_cmake + colcon (ros:rolling-ros-base, Ubuntu 26.04); the runtime stage is plain Ubuntu 26.04.
# Nothing of ROS is in the image, so the one image serves every supported distribution (#24): the daemon
# probes the shims of Jazzy, Lyrical and Rolling processes on the host and in other containers. Everything else
# (building, the tutorial, CI) happens in the development container of README section 4.
FROM ros:rolling-ros-base AS build
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
      build-essential cmake pkg-config clang llvm libbpf-dev bpftool \
      libelf-dev zlib1g-dev libyaml-dev libjson-c-dev ros-rolling-ament-cmake \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY ros2ebpf_exporter ros2ebpf_exporter
COPY ros2ebpf_daemon ros2ebpf_daemon
ARG BPF_TARGET_ARCH=
RUN . /opt/ros/rolling/setup.sh \
    && colcon build --merge-install --install-base /opt/ros2ebpf --packages-up-to ros2ebpf_daemon \
         --event-handlers console_cohesion+ \
         --cmake-args -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF ${BPF_TARGET_ARCH:+-DBPF_TARGET_ARCH=$BPF_TARGET_ARCH}

FROM ubuntu:26.04
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
      libbpf1 libelf1t64 zlib1g libyaml-0-2 libjson-c5 curl ca-certificates \
    && rm -rf /var/lib/apt/lists/*
# binaries, example configs and the BPF objects / offsets helpers; the ament index and setup files are not needed
COPY --from=build /opt/ros2ebpf/bin/ /usr/local/bin/
COPY --from=build /opt/ros2ebpf/etc/ /usr/local/etc/
COPY --from=build /opt/ros2ebpf/share/ros2ebpf_daemon/ /usr/local/share/ros2ebpf_daemon/
COPY docker/entrypoint.sh /usr/local/bin/entrypoint.sh
RUN mkdir -p /etc/ros2ebpf /run/ros2ebpf \
    && cp /usr/local/etc/ros2ebpf/config.example.yaml /etc/ros2ebpf/config.example.yaml \
    && cp /usr/local/etc/ros2ebpf/expectations.example.yaml /etc/ros2ebpf/expectations.example.yaml
EXPOSE 9477 9478
HEALTHCHECK --interval=30s --timeout=5s CMD ros2ebpf-ctl status -q || exit 1
ENTRYPOINT ["/usr/local/bin/entrypoint.sh"]
CMD ["ros2ebpfd"]
