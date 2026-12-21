#!/bin/bash

#####################################################################
# ros2ebpf: ROS 2 endpoint statistics via eBPF.
#
# This script builds and tests ros2ebpf against one ROS 2 distribution,
# ROS2EBPF_CI_DISTRO (default: rolling). One branch serves every supported
# distribution (fujitatomoya/ros2ebpf#24): the daemon probes
# librmw_implementation.so through struct offsets of rmw, a row per
# distribution in ros2ebpf_daemon/src/offsets.c, and the CLI is a ros2cli
# plugin.
#
# rolling: a *source* build of mainline head inside the ros2dev container
# image, see https://github.com/fujitatomoya/ros2_devenv_builder. rmw,
# rmw_implementation, ros2cli, statistics_msgs, demo_nodes_cpp and
# action_tutorials_cpp (with everything they need) are built from source
# here.
#
# A released distribution (jazzy, lyrical): its *binaries*, in the official
# ros:<distro>-ros-base image, which is what the packages of that
# distribution are built and run against. Nothing of ROS is built: the
# dependencies of the ros2ebpf packages are installed with rosdep and the
# demo nodes with apt.
#
# Then, the same for both: the ros2ebpf packages are built and tested, the
# offset table row of the distribution is checked against its rmw headers,
# the daemon attaches its uprobes to its librmw_implementation.so,
# `ros2 ebpf start` / `stop` on its ros2cli drive the daemon's lifecycle, and
# the end-to-end test runs its demo nodes under the daemon and asserts on the
# metrics. Then the daemon log is checked on stderr and in the journal, the
# opt-in topic statistics are read from /statistics, and
# the last step runs nodes in other pid namespaces than the daemon's.
#
# To avoid updating and modifying the files under `.github/workflows`,
# this script should be adjusted accordingly, and `.github/workflows`
# just calls this script in the workflow pipeline. The same script runs
# locally (privileged for the BPF programs, host pid namespace so the daemon
# sees the processes on the host and in its containers, as in any containerised deployment):
#
#   docker run --rm --privileged --pid host -v "$PWD":/src:ro -w /src \
#     tomoyafujita/ros2dev:rolling ./scripts/github_workflows.sh
#
#   docker run --rm --privileged --pid host -v "$PWD":/src:ro -w /src -e ROS2EBPF_CI_DISTRO=jazzy \
#     --entrypoint "" ros:jazzy-ros-base ./scripts/github_workflows.sh
#
# Uprobes belong to a file, not to a container: on a machine where other containers of the same
# ros:<distro> image run ROS processes, those share the librmw_implementation.so of the image
# layer and are probed and counted too. A GitHub runner has none.
#
# The ros2dev image is amd64 only. On aarch64 (the arm64 CI job, on an arm64 runner) the script
# runs in the official ros:<distro>-ros-base image instead, with ROS2EBPF_CI_ROSDEP=1 to install
# the build dependencies with rosdep first; everything else is the same, on an aarch64 kernel.
# --entrypoint "": the entrypoint of that image sources /opt/ros/<distro>/setup.bash, and the
# source build would then sit on top of the released packages. GitHub Actions replaces the
# entrypoint of a job container, so CI runs without it too:
#
#   docker run --rm --privileged --pid host -v "$PWD":/src:ro -w /src -e ROS2EBPF_CI_ROSDEP=1 \
#     --entrypoint "" ros:rolling-ros-base ./scripts/github_workflows.sh
#
# The interactive version of the same build, in the same container, is
# the README demo (development container); docs/development.md has the rest.
#
#####################################################################

########################
# Function Definitions #
########################

function mark {
    export $1=`pwd`;
}

function exit_trap() {
    # shellcheck disable=SC2317  # Don't warn about unreachable commands in this function
    if [ $? != 0 ]; then
        echo "Command [$BASH_COMMAND] is failed"
        [ -f /tmp/ros2ebpfd.log ] && { echo "--- ros2ebpfd log (tail)"; tail -40 /tmp/ros2ebpfd.log; }
        exit 1
    fi
}

function install_prerequisites () {
    trap exit_trap ERR
    echo "[${FUNCNAME[0]}]: update and install dependent packages."
    apt update && apt upgrade -y
    # bpftool is a package of its own on Ubuntu 26.04. On Ubuntu 24.04 (Jazzy) it is a virtual
    # package: linux-tools-generic has the binary, and `bpftool` on PATH is a wrapper that only
    # runs the one built for the running kernel, which a container does not have.
    local bpftool_pkg=bpftool
    apt-cache show bpftool 2>/dev/null | grep -q '^Package: bpftool$' || bpftool_pkg=linux-tools-generic
    # the ros2dev image has every ROS build dependency; the BPF toolchain is ours.
    # python3-colorama: ros2cli mainline dependency newer than the image's rosdep run.
    apt install -y git clang llvm libbpf-dev ${bpftool_pkg} libelf-dev zlib1g-dev \
        libyaml-dev libjson-c-dev pkg-config python3-pytest python3-flake8 python3-yaml \
        python3-colorama
    clang --version | head -1
    local candidate
    for candidate in bpftool /usr/lib/linux-tools/*/bpftool /usr/lib/linux-tools-*/bpftool; do
        if ${candidate} version > /dev/null 2>&1; then BPFTOOL=${candidate}; break; fi
    done
    [ -n "${BPFTOOL:-}" ] || { echo "no working bpftool (package ${bpftool_pkg})"; exit 1; }
    export BPFTOOL
    ${BPFTOOL} version
    cd $there
}

function setup_colcon_env () {
    trap exit_trap ERR
    echo "[${FUNCNAME[0]}]: set up colcon build environment."
    mkdir -p ${COLCON_WORKSPACE}/src
    cd ${COLCON_WORKSPACE}
    # move ros2ebpf directory to colcon workspace (without a previous local build)
    rm -rf ${COLCON_WORKSPACE}/src/ros2ebpf
    cp -rf $there ${COLCON_WORKSPACE}/src/ros2ebpf
    rm -rf ${COLCON_WORKSPACE}/src/ros2ebpf/{build,install,log}
    # a released distribution: its binaries, nothing of ROS to import
    [ "${ROS2EBPF_CI_ROS}" = source ] || return 0
    # mainline source; rmw, rmw_implementation, ros2cli, demo_nodes_cpp and action_tutorials_cpp with their
    # dependencies are built below
    vcs import --shallow --input https://raw.githubusercontent.com/ros2/ros2/${ROS_DISTRO}/ros2.repos src
    # One RMW (Fast DDS, the default) is all the daemon needs to be probed through; the other RMW
    # implementations and their vendored middlewares (Zenoh's Rust build above all) cost most of
    # the disk and time of a full build and do not fit a GitHub-hosted runner.
    local skip
    for skip in ros2/rmw_zenoh ros2/rmw_connextdds ros2/rmw_cyclonedds eclipse-cyclonedds/cyclonedds \
                eclipse-iceoryx/iceoryx ros2/rmw_fastrtps/rmw_fastrtps_dynamic_cpp; do
        [ -d "src/${skip}" ] && touch "src/${skip}/COLCON_IGNORE"
    done
    df -h /tmp | tail -1
}

function install_build_dependencies () {
    # A released distribution: the dependencies of the ros2ebpf packages with rosdep, from the
    # binaries of the distribution (this is also the check of the keys in their package.xml), and
    # the nodes of the end-to-end test with apt.
    # The source build, only with ROS2EBPF_CI_ROSDEP=1: the ros2dev image has every build
    # dependency of the distro already, but it is amd64 only. The arm64 job runs in
    # ros:<distro>-ros-base instead (vcs, colcon, rosdep, compilers), so the system dependencies of
    # the packages built here (mainline up to rmw, ros2cli, demo_nodes_cpp and
    # action_tutorials_cpp, plus ros2ebpf) are installed with rosdep.
    trap exit_trap ERR
    [ "${ROS2EBPF_CI_ROS}" = binary ] || [ "${ROS2EBPF_CI_ROSDEP:-0}" = 1 ] || return 0
    echo "[${FUNCNAME[0]}]: install the build dependencies with rosdep."
    cd ${COLCON_WORKSPACE}
    rosdep update --rosdistro ${ROS_DISTRO}
    # libbpf-dev and bpftool have no rosdep key yet, install_prerequisites installed them.
    if [ "${ROS2EBPF_CI_ROS}" = binary ]; then
        rosdep install -y --rosdistro ${ROS_DISTRO} --ignore-src --from-paths src/ros2ebpf \
            --skip-keys "libbpf-dev bpftool"
        local pkg=ros-${ROS_DISTRO}
        apt install -y ${pkg}-rmw-implementation ${pkg}-rclpy ${pkg}-demo-nodes-cpp \
            ${pkg}-action-tutorials-cpp ${pkg}-example-interfaces
        cd $there
        return 0
    fi
    local paths
    paths=$(colcon list --paths-only --packages-up-to rmw ros2cli statistics_msgs demo_nodes_cpp action_tutorials_cpp ${ROS2EBPF_PACKAGES})
    # Skipped keys: the packages under COLCON_IGNORE (setup_colcon_env), which rosdep would
    # otherwise install as binaries (rmw_connextdds pulls RTI Connext, whose license prompt stops
    # apt), and their vendored middlewares.
    local skip
    skip="libbpf-dev bpftool $(find src -name COLCON_IGNORE -printf '%h\n' | while read -r d; do
        find "$d" -name package.xml -exec sed -n 's|.*<name>\(.*\)</name>.*|\1|p' {} \; ; done | tr '\n' ' ')"
    echo "rosdep skip keys: ${skip}"
    # shellcheck disable=SC2086  # one argument per path
    rosdep install -y --rosdistro ${ROS_DISTRO} --ignore-src --from-paths ${paths} --skip-keys "${skip}"
    cd $there
}

function build_colcon_package () {
    trap exit_trap ERR
    echo "[${FUNCNAME[0]}]: build the ros2ebpf packages on ROS 2 ${ROS_DISTRO} (${ROS2EBPF_CI_ROS})."
    cd ${COLCON_WORKSPACE}
    if [ "${ROS2EBPF_CI_ROS}" = binary ]; then
        # shellcheck disable=SC1090  # the underlay of the distribution
        source ${ROS_PREFIX}/setup.bash
        colcon build --merge-install --event-handlers console_cohesion+ \
            --packages-select ${ROS2EBPF_PACKAGES} \
            --cmake-args -DCMAKE_BUILD_TYPE=Debug
        ./install/bin/ros2ebpfd --version
        return 0
    fi
    # Mainline first: ros2cli pulls rclpy, rcl and rmw_implementation (with Fast DDS),
    # demo_nodes_cpp adds rclcpp, action_tutorials_cpp adds rclcpp_action and the Fibonacci action
    # server, statistics_msgs is the message of the topic statistics node of ros2ebpf.
    # Release and no test targets keep it within the runner's disk;
    # the build trees are dropped afterwards, install/ is all the rest needs.
    # RMW_IMPLEMENTATION_DISABLE_RUNTIME_SELECTION=OFF: with a single RMW available,
    # rmw_implementation would link to it directly and not build librmw_implementation.so, the
    # library the daemon probes.
    colcon build --merge-install --event-handlers console_cohesion+ \
        --packages-up-to rmw ros2cli statistics_msgs demo_nodes_cpp action_tutorials_cpp \
        --cmake-args -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF \
                     -DRMW_IMPLEMENTATION_DISABLE_RUNTIME_SELECTION=OFF
    du -sh build install | tr '\n' ' '; echo; df -h /tmp | tail -1
    rm -rf build
    # then the ros2ebpf packages with their tests
    colcon build --merge-install --event-handlers console_cohesion+ \
        --packages-select ${ROS2EBPF_PACKAGES} \
        --cmake-args -DCMAKE_BUILD_TYPE=Debug
    ./install/bin/ros2ebpfd --version
}

function test_colcon_package () {
    trap exit_trap ERR
    echo "[${FUNCNAME[0]}]: test the ros2ebpf packages."
    cd ${COLCON_WORKSPACE}
    source ./install/setup.bash
    colcon test --merge-install --event-handlers console_cohesion+ --packages-select ${ROS2EBPF_PACKAGES}
    colcon test-result --verbose
    (cd src/ros2ebpf/ros2ebpf && python3 -m flake8 --select=E,W,F --extend-ignore=W503 --max-line-length=120 ros2ebpf test)
}

function check_rmw_offsets () {
    trap exit_trap ERR
    echo "[${FUNCNAME[0]}]: compare src/offsets.c with the rmw headers of ${ROS_DISTRO} (${ROS2EBPF_CI_ROS})."
    cd ${COLCON_WORKSPACE}
    local arch
    arch=$(uname -m)
    local expected
    expected=$(sed -n "s/.*{ *\"${ROS_DISTRO}\", *\"${arch}\", *\([0-9, ]*[0-9]\) *}.*/\1/p" \
        src/ros2ebpf/ros2ebpf_daemon/src/offsets.c | tr -d ',')
    local out
    out=$(sh src/ros2ebpf/ros2ebpf_daemon/offsets/gen.sh "${ROS_PREFIX}" "${ROS_DISTRO}")
    echo "$out"
    local actual
    actual=$(echo "$out" | sed -n 's/.*{ *"[^"]*", *"[^"]*", *\([0-9, ]*[0-9]\) *}.*/\1/p' | tr -d ',')
    if [ -z "$expected" ] || [ "$expected" != "$actual" ]; then
        echo "offset table row (${ROS_DISTRO}, ${arch}) = [${expected}] does not match the rmw of ${ROS_DISTRO} = [${actual}]: update src/offsets.c"
        exit 1
    fi
    echo "offsets for (${ROS_DISTRO}, ${arch}) match the rmw of ${ROS_DISTRO}: ${actual}"
}

function start_daemon () {
    # `ros2 ebpf start` (the ros2cli of the distribution) spawns the daemon detached, as root here,
    # so no sudo. The container runs privileged in the host pid namespace (see
    # .github/workflows/ci.yaml): the daemon loads its BPF objects on the runner kernel (verifier
    # check) and attaches the uprobes to the librmw_implementation.so of the distribution: the one
    # that was just built from mainline source, or the released binary under /opt/ros/<distro>.
    trap exit_trap ERR
    cd ${COLCON_WORKSPACE}
    ros2 ebpf --socket /tmp/r2e.sock start -c /tmp/ci.yaml --log-level info \
        --log-file /tmp/ros2ebpfd.log --timeout 30
    DAEMON_PID=$(./install/bin/ros2ebpf-ctl -s /tmp/r2e.sock status | sed -n 's/^ *"pid": *\([0-9]*\).*/\1/p' | head -1)
    [ -n "${DAEMON_PID}" ] || { echo "no pid in status"; exit 1; }
    echo "ros2ebpfd pid ${DAEMON_PID}"
}

function stop_daemon () {
    trap exit_trap ERR
    cd ${COLCON_WORKSPACE}
    ros2 ebpf --socket /tmp/r2e.sock stop
    if [ -n "${DAEMON_PID:-}" ] && kill -0 ${DAEMON_PID} 2>/dev/null; then
        echo "ros2ebpfd (pid ${DAEMON_PID}) still alive after stop"
        exit 1
    fi
}

function verify_daemon () {
    trap exit_trap ERR
    echo "[${FUNCNAME[0]}]: load the BPF objects, probe the librmw_implementation.so of ${ROS_DISTRO}, query the daemon."
    cd ${COLCON_WORKSPACE}
    mount -t bpf bpf /sys/fs/bpf 2>/dev/null || true
    # the shim of the source build is not under /opt/ros/: the daemon takes it for rolling. The one
    # of a released distribution is /opt/ros/<distro>/lib/librmw_implementation.so, which names it.
    cat > /tmp/ci.yaml <<YAML
host: e2e
shims:
  - path: ${ROS_PREFIX}/lib/librmw_implementation.so
discover_shims: false
exporter: {listen: 127.0.0.1:19477}
control: {socket: /tmp/r2e.sock}
pin_root: /sys/fs/bpf/ros2ebpf-ci
YAML
    ./install/bin/ros2ebpfd --check -c /tmp/ci.yaml
    start_daemon
    ./install/bin/ros2ebpf-ctl -s /tmp/r2e.sock status
    local metrics
    metrics=$(./install/bin/ros2ebpf-ctl -s /tmp/r2e.sock metrics)
    echo "$metrics" | grep -E '^ros2ebpf_(build_info|map_abi|host_info|probes_attached|probes_configured)'
    local attached configured
    attached=$(echo "$metrics" | sed -n 's/^ros2ebpf_probes_attached{[^}]*} //p')
    configured=$(echo "$metrics" | sed -n 's/^ros2ebpf_probes_configured{[^}]*} //p')
    if [ -z "$attached" ] || [ "$attached" != "$configured" ]; then
        echo "probe links attached ($attached) != configured ($configured)"
        exit 1
    fi
    echo "$metrics" | grep -q "offset_table=\"${ROS_DISTRO}/" || { echo "offset table ${ROS_DISTRO}/* not in use"; exit 1; }
    # the CLI on the ros2cli of the distribution
    ros2 ebpf --help > /dev/null
    ROS2EBPF_SOCKET=/tmp/r2e.sock ros2 ebpf status
}

function action_client_script () {
    # An action client that stays: the Fibonacci client of action_tutorials_cpp exits with its
    # result, and the series of a process go with it. Every 4 s a goal of order 3 (the server
    # answers after 2 s), and once a goal the server rejects (order > 46). rclpy hands rmw the C
    # structs of the messages and the rclcpp server the C++ ones: the probes read both.
    # The type is the one the server has: example_interfaces/action/Fibonacci on mainline,
    # action_tutorials_interfaces/action/Fibonacci in the distributions before the move.
    cat > "$1" <<'PY'
import importlib
import time

import rclpy
import rclpy.action
from rclpy.action import ActionClient
from rclpy.node import Node

rclpy.init()
node = Node('e2e_action_client')
# a method of the node since Lyrical, a function of rclpy.action before
names_and_types = getattr(node, 'get_action_names_and_types', None) or (
    lambda: rclpy.action.get_action_names_and_types(node))
types = []
deadline = time.monotonic() + 30
while not types and time.monotonic() < deadline:
    rclpy.spin_once(node, timeout_sec=0.5)
    types = [t for name, t in names_and_types() if name == '/fibonacci']
assert types, 'no action server'
package, _, name = types[0][0].split('/')
Fibonacci = getattr(importlib.import_module(package + '.action'), name)
print('action type', types[0][0], flush=True)
client = ActionClient(node, Fibonacci, 'fibonacci')
assert client.wait_for_server(timeout_sec=30), 'no action server'


def goal(order):
    future = client.send_goal_async(Fibonacci.Goal(order=order), feedback_callback=lambda feedback: None)
    rclpy.spin_until_future_complete(node, future)
    handle = future.result()
    if handle.accepted:
        result = handle.get_result_async()
        rclpy.spin_until_future_complete(node, result)


goal(3)
goal(50)
while rclpy.ok():
    rclpy.spin_once(node, timeout_sec=2)
    goal(3)
PY
}

function end_to_end () {
    # The demo nodes of the distribution (talker, listener, add_two_ints server + a client once per
    # second, the Fibonacci action server + an action client) run under the daemon; assertions on
    # `ros2ebpf-ctl metrics`.
    trap exit_trap ERR
    echo "[${FUNCNAME[0]}]: end-to-end with the demo nodes of ${ROS_DISTRO} (${ROS2EBPF_CI_ROS})."
    cd ${COLCON_WORKSPACE}
    local bin=${ROS_PREFIX}/lib/demo_nodes_cpp
    export ROS_DOMAIN_ID=5
    $bin/talker > /dev/null 2>&1 &
    $bin/listener > /dev/null 2>&1 &
    $bin/add_two_ints_server > /dev/null 2>&1 &
    ( while true; do $bin/add_two_ints_client > /dev/null 2>&1 || true; sleep 1; done ) &
    ${ROS_PREFIX}/lib/action_tutorials_cpp/fibonacci_action_server > /tmp/action_server.log 2>&1 &
    action_client_script /tmp/action_client.py
    python3 /tmp/action_client.py > /tmp/action_client.log 2>&1 &
    DEMO_PIDS=$(jobs -p | tr '\n' ' ')
    sleep 10

    m() { ./install/bin/ros2ebpf-ctl -s /tmp/r2e.sock metrics; }
    val() { m | grep -F "$1" | grep -v '^#' | awk '{print $NF}' | head -1; }
    local fail=0
    check() {  # check <description> <grep pattern>
        if m | grep -qE "$2"; then echo "PASS $1"; else echo "FAIL $1 (pattern: $2)"; fail=1; fi
    }
    check "talker publishes /chatter in domain ${ROS_DOMAIN_ID}" "^ros2_rmw_publish_total\{host=\"e2e\",domain_id=\"${ROS_DOMAIN_ID}\",comm=\"talker\",topic=\"/chatter\"\} [1-9]"
    check "listener takes /chatter"                     "^ros2_rmw_take_total\{host=\"e2e\",domain_id=\"${ROS_DOMAIN_ID}\",comm=\"listener\",topic=\"/chatter\"\} [1-9]"
    check "service requests on the server side"         "^ros2_rmw_service_request_total\{.*comm=\"add_two_ints_se\",service=\"/add_two_ints\",side=\"server\"\} [1-9]"
    check "service responses on the server side"        "^ros2_rmw_service_response_total\{.*comm=\"add_two_ints_se\",service=\"/add_two_ints\",side=\"server\"\} [1-9]"
    check "publish period histogram has samples"        "^ros2_rmw_publish_period_seconds_count\{.*comm=\"talker\",topic=\"/chatter\"\} [1-9]"
    if m | grep -q 'topic="/rosout"'; then echo "FAIL /rosout should be excluded"; fail=1; else echo "PASS /rosout excluded"; fi
    check "process identity"                            "^ros2_process_info\{host=\"e2e\",comm=\"talker\",pid=\"[0-9]+\",domain_id=\"${ROS_DOMAIN_ID}\",rmw=\"rmw_[a-z_]+\""
    check "host info with the ${ROS_DISTRO} offset table" "^ros2ebpf_host_info\{.*offset_table=\"${ROS_DISTRO}/[a-z0-9_]+\""
    local nr
    nr=$(val 'ros2ebpf_name_read_failures_total{host="e2e"}')
    if [ "$nr" = "0" ]; then echo "PASS no name read failures"; else echo "FAIL name read failures: $nr"; fail=1; fi

    # the action /fibonacci: rclcpp server (comm fibonacci_actio), rclpy client (comm python3)
    local act="domain_id=\"${ROS_DOMAIN_ID}\",comm=\"fibonacci_actio\",action=\"/fibonacci\""
    local actc="domain_id=\"${ROS_DOMAIN_ID}\",comm=\"python3\",action=\"/fibonacci\""
    local i
    for i in $(seq 30); do      # the first goal: discovery, then 2 s on the server
        m | grep -qE "^ros2_rmw_action_result_total\{host=\"e2e\",${actc},side=\"client\",status=\"succeeded\"\} [1-9]" && break
        sleep 1
    done
    sleep 1                     # the goal the server rejects follows the first result
    check "action: goal requests on the server side"     "^ros2_rmw_action_request_total\{host=\"e2e\",${act},call=\"send_goal\",side=\"server\"\} [2-9]"
    check "action: goal requests on the client side"     "^ros2_rmw_action_request_total\{host=\"e2e\",${actc},call=\"send_goal\",side=\"client\"\} [2-9]"
    check "action: goal accepted (server)"               "^ros2_rmw_action_goal_total\{host=\"e2e\",${act},side=\"server\",accepted=\"true\"\} [1-9]"
    check "action: goal rejected once (server)"          "^ros2_rmw_action_goal_total\{host=\"e2e\",${act},side=\"server\",accepted=\"false\"\} 1$"
    check "action: goal rejected once (client)"          "^ros2_rmw_action_goal_total\{host=\"e2e\",${actc},side=\"client\",accepted=\"false\"\} 1$"
    check "action: result succeeded (server)"            "^ros2_rmw_action_result_total\{host=\"e2e\",${act},side=\"server\",status=\"succeeded\"\} [1-9]"
    check "action: result succeeded (client)"            "^ros2_rmw_action_result_total\{host=\"e2e\",${actc},side=\"client\",status=\"succeeded\"\} [1-9]"
    check "action: no aborted result"                    "^ros2_rmw_action_result_total\{host=\"e2e\",${act},side=\"server\",status=\"aborted\"\} 0$"
    check "action: feedback published by the server"     "^ros2_rmw_action_feedback_total\{host=\"e2e\",${act},side=\"server\"\} [1-9]"
    check "action: feedback taken by the client"         "^ros2_rmw_action_feedback_total\{host=\"e2e\",${actc},side=\"client\"\} [1-9]"
    check "action: endpoints stay in the service series" "^ros2_rmw_service_request_total\{.*comm=\"fibonacci_actio\",service=\"/fibonacci/_action/send_goal\",side=\"server\"\} [2-9]"
    # goal request to result response: 2 s on the server (two periods of its 1 Hz loop), on both sides
    local side dsum dcount
    for side in server:"${act}" client:"${actc}"; do
        dsum=$(val "ros2_rmw_action_goal_duration_seconds_sum{host=\"e2e\",${side#*:},side=\"${side%%:*}\"}")
        dcount=$(val "ros2_rmw_action_goal_duration_seconds_count{host=\"e2e\",${side#*:},side=\"${side%%:*}\"}")
        if awk -v s="${dsum:-0}" -v c="${dcount:-0}" 'BEGIN { exit !(c >= 1 && s / c > 1.5 && s / c < 4) }'; then
            echo "PASS action: goal duration on the ${side%%:*} side ($dsum s over $dcount goals)"
        else
            echo "FAIL action: goal duration on the ${side%%:*} side (sum '$dsum', count '$dcount')"; fail=1
        fi
    done

    local c1 c2
    c1=$(val 'ros2_rmw_publish_total{host="e2e",domain_id="'${ROS_DOMAIN_ID}'",comm="talker",topic="/chatter"}'); sleep 3
    c2=$(val 'ros2_rmw_publish_total{host="e2e",domain_id="'${ROS_DOMAIN_ID}'",comm="talker",topic="/chatter"}')
    if [ "${c2:-0}" -gt "${c1:-0}" ]; then echo "PASS counter grows ($c1 -> $c2)"; else echo "FAIL counter did not grow ($c1 -> $c2)"; fail=1; fi

    # process exit sweep: short-lived add_two_ints_client pids must not accumulate
    local procs
    procs=$(m | grep -c '^ros2_process_info' || true)
    if [ "$procs" -le 8 ]; then echo "PASS exited processes are swept ($procs process series)"; else echo "FAIL $procs process series: exit sweep not working"; fail=1; fi

    # enable / disable round trip through the control socket
    ./install/bin/ros2ebpf-ctl -s /tmp/r2e.sock disable take > /dev/null
    if ./install/bin/ros2ebpf-ctl -s /tmp/r2e.sock status | tr -d ' \n' | grep -q '"take":{"configured":false,"enabled":false'; then echo "PASS disable take -> family off"; else echo "FAIL disable take"; fail=1; fi
    ./install/bin/ros2ebpf-ctl -s /tmp/r2e.sock status -q && echo "PASS status stays healthy (family no longer requested)" || { echo "FAIL healthy after disable"; fail=1; }
    ./install/bin/ros2ebpf-ctl -s /tmp/r2e.sock enable take > /dev/null
    if ./install/bin/ros2ebpf-ctl -s /tmp/r2e.sock status | tr -d ' \n' | grep -q '"take":{"configured":true,"enabled":true,"attached":2,"expected":2'; then echo "PASS enable take -> 2/2 links"; else echo "FAIL re-enable take"; fail=1; fi

    # stop / start: counters survive through the pinned maps
    local before after
    before=$(val 'ros2_rmw_publish_total{host="e2e",domain_id="'${ROS_DOMAIN_ID}'",comm="talker",topic="/chatter"}')
    stop_daemon
    start_daemon; sleep 3
    after=$(val 'ros2_rmw_publish_total{host="e2e",domain_id="'${ROS_DOMAIN_ID}'",comm="talker",topic="/chatter"}')
    if [ "${after:-0}" -ge "${before:-1}" ]; then echo "PASS counters survived daemon restart ($before -> $after)"; else echo "FAIL counters reset on restart ($before -> $after)"; fail=1; fi

    # reset through the control socket: counters restart from zero, probes stay attached, pids are re-resolved
    before=$(val 'ros2_rmw_publish_total{host="e2e",domain_id="'${ROS_DOMAIN_ID}'",comm="talker",topic="/chatter"}')
    ./install/bin/ros2ebpf-ctl -s /tmp/r2e.sock reset > /dev/null; sleep 2
    after=$(val 'ros2_rmw_publish_total{host="e2e",domain_id="'${ROS_DOMAIN_ID}'",comm="talker",topic="/chatter"}')
    if [ -n "$after" ] && [ "$after" -lt "${before:-0}" ]; then echo "PASS reset: counters restarted from zero ($before -> $after)"; else echo "FAIL reset ($before -> $after)"; fail=1; fi
    check "process identity resolved again after reset"  "^ros2_process_info\{host=\"e2e\",comm=\"talker\",pid=\"[0-9]+\",domain_id=\"${ROS_DOMAIN_ID}\""
    ./install/bin/ros2ebpf-ctl -s /tmp/r2e.sock status -q && echo "PASS status healthy after reset" || { echo "FAIL healthy after reset"; fail=1; }

    # the CLI against the running daemon
    ROS2EBPF_SOCKET=/tmp/r2e.sock ros2 ebpf status
    ROS2EBPF_SOCKET=/tmp/r2e.sock ros2 ebpf top --once
    # doctor reports the pid namespace of the daemon it reaches (`pid_namespace` of status), not its own
    if ros2 ebpf doctor --config /tmp/ci.yaml | grep -q 'pid namespace of ros2ebpfd'; then echo "PASS doctor reports the pid namespace of the daemon"; else echo "FAIL doctor: no pid namespace of ros2ebpfd"; fail=1; fi
    # the TUI: one plain frame, then the real curses UI for a few seconds under a pseudo-terminal
    local frame
    frame=$(ROS2EBPF_SOCKET=/tmp/r2e.sock ros2 ebpf monitor --once --interval 2)
    echo "$frame"
    echo "$frame" | grep -q 'local: healthy 17/17 links' || { echo "FAIL monitor --once health line"; fail=1; }
    echo "$frame" | grep -qE 'publisher +/chatter +5 +talker' || { echo "FAIL monitor --once talker row"; fail=1; }
    echo "$frame" | grep -qE 'subscription +/chatter +5 +listener' || { echo "FAIL monitor --once listener row"; fail=1; }
    ROS2EBPF_SOCKET=/tmp/r2e.sock ros2 ebpf monitor --once --view health | grep -q 'healthy: yes' || { echo "FAIL monitor --once health view"; fail=1; }
    ROS2EBPF_SOCKET=/tmp/r2e.sock ros2 ebpf monitor --once --view processes | grep -qE '[0-9]+ +talker +5 +rmw_' || { echo "FAIL monitor --once processes view"; fail=1; }
    # `script` gives the UI a pseudo-terminal and forwards its stdin to it: switch views, then quit
    # with `q`. `timeout --foreground` keeps the UI in the foreground process group (a background
    # one reading the tty is stopped by SIGTTIN); -k is the safety net.
    rm -f /tmp/monitor.tty
    ( sleep 4; printf 'p'; sleep 1; printf 'h'; sleep 1; printf 'e'; sleep 1; printf 'q' ) | \
        TERM=xterm-256color COLUMNS=160 LINES=40 script -qec \
        "ROS2EBPF_SOCKET=/tmp/r2e.sock timeout --foreground -k 3 20 ros2 ebpf monitor --interval 1" /tmp/monitor.tty > /dev/null
    local tty_rc=$?
    if [ "$tty_rc" = 0 ] && grep -aq '/chatter' /tmp/monitor.tty && grep -aq 'Pub Hz' /tmp/monitor.tty \
       && grep -aq 'healthy: yes' /tmp/monitor.tty; then
        echo "PASS curses monitor under a pty: endpoints, processes and health views, quit with q"
    else
        echo "FAIL curses monitor under a pty (exit $tty_rc)"; sed 's/\x1b\[[0-9;?]*[A-Za-z]//g' /tmp/monitor.tty | tail -20; fail=1
    fi

    # #20: a client that keeps its control connection (the monitor asks every 2 s on one connection)
    # held the daemon's loop, and Prometheus got "context deadline exceeded" for as long as it ran.
    # A connected client, and a TCP connection that says nothing: /metrics over HTTP and a second
    # control client are answered meanwhile.
    python3 - > /tmp/held_client.log 2>&1 <<'PY' &
import time

from ros2ebpf.api import UnixClient

client = UnixClient('/tmp/r2e.sock')
for _ in range(8):
    client.call('status')
    client.call('snapshot')
    time.sleep(1)
client.close()
PY
    local held=$!
    sleep 2
    exec 9<>/dev/tcp/127.0.0.1/19477
    scrape() { python3 -c "import urllib.request; body = urllib.request.urlopen('http://127.0.0.1:19477/metrics', timeout=3).read(); assert b'ros2_rmw_publish_total' in body"; }
    if scrape; then echo "PASS /metrics over HTTP while a control client stays connected and a connection says nothing"; else echo "FAIL /metrics while a control client stays connected (#20)"; fail=1; fi
    if timeout 3 ./install/bin/ros2ebpf-ctl -s /tmp/r2e.sock -q status; then echo "PASS a second control client meanwhile"; else echo "FAIL a second control client while another stays connected (#20)"; fail=1; fi
    if wait $held; then echo "PASS the connected client got its 16 answers"; else echo "FAIL the connected client"; cat /tmp/held_client.log; fail=1; fi
    exec 9>&-
    # one connection, two requests further apart than the 5 s after which an idle one was closed
    if ROS2EBPF_SOCKET=/tmp/r2e.sock ros2 ebpf monitor --once --interval 6 | grep -q 'local: healthy'; then echo "PASS monitor with 6 s between its requests"; else echo "FAIL monitor --interval 6: connection closed between two requests"; fail=1; fi

    # histogram bounds: the counts recorded under other bounds must not survive a change, neither on
    # reload nor on restart; a reload without a change keeps them. The talker publishes at 1 Hz.
    hcount() { val 'ros2_rmw_publish_period_seconds_count{host="e2e",domain_id="'${ROS_DOMAIN_ID}'",comm="talker",topic="/chatter"}'; }
    pcount() { val 'ros2_rmw_publish_total{host="e2e",domain_id="'${ROS_DOMAIN_ID}'",comm="talker",topic="/chatter"}'; }
    # The goal duration histogram of an action has its own bounds (action_duration_buckets_seconds): a
    # change of the publish bounds leaves it alone, a change of its own restarts it. A goal every 4 s.
    acount() { val "ros2_rmw_action_goal_duration_seconds_count{host=\"e2e\",${act},side=\"server\"}"; }
    local ctl="./install/bin/ros2ebpf-ctl -s /tmp/r2e.sock" h1 h2 p1 p2 a1 a2
    sleep 8
    h1=$(hcount); $ctl reload > /dev/null; h2=$(hcount)
    if [ -n "$h2" ] && [ "${h1:-0}" -ge 6 ] && [ "$h2" -ge "$h1" ]; then echo "PASS reload without a change keeps the histogram ($h1 -> $h2)"; else echo "FAIL reload without a change ($h1 -> $h2)"; fail=1; fi
    h1=$(hcount); p1=$(pcount); a1=$(acount)
    echo 'histogram_buckets_seconds: [0.5, 2]' >> /tmp/ci.yaml
    $ctl reload > /dev/null; h2=$(hcount); p2=$(pcount); a2=$(acount)
    if [ -n "$h2" ] && [ "$h2" -le 2 ] && [ "$p2" -ge "$p1" ]; then echo "PASS reload with other bounds restarts the histogram ($h1 -> $h2), counter goes on ($p1 -> $p2)"; else echo "FAIL reload with other bounds (histogram $h1 -> $h2, counter $p1 -> $p2)"; fail=1; fi
    if [ -n "$a2" ] && [ "${a1:-0}" -ge 2 ] && [ "$a2" -ge "$a1" ]; then echo "PASS reload with other publish bounds keeps the goal duration histogram ($a1 -> $a2)"; else echo "FAIL goal duration histogram after a change of the publish bounds ($a1 -> $a2)"; fail=1; fi
    echo 'action_duration_buckets_seconds: [1, 3]' >> /tmp/ci.yaml
    a1=$(acount); $ctl reload > /dev/null; a2=$(acount)
    if [ -n "$a2" ] && [ "${a1:-0}" -ge 2 ] && [ "$a2" -le 1 ]; then echo "PASS reload with other action bounds restarts the goal duration histogram ($a1 -> $a2)"; else echo "FAIL reload with other action bounds ($a1 -> $a2)"; fail=1; fi
    check "action: goal duration with the new bounds"    "^ros2_rmw_action_goal_duration_seconds_bucket\{host=\"e2e\",${act},side=\"server\",le=\"3\"\}"
    sleep 8
    h1=$(hcount); p1=$(pcount)
    stop_daemon
    sed -i 's/^histogram_buckets_seconds:.*/histogram_buckets_seconds: [0.7, 3]/' /tmp/ci.yaml
    start_daemon; h2=$(hcount); p2=$(pcount)
    if [ -n "$h2" ] && [ "${h1:-0}" -ge 6 ] && [ "$h2" -le 4 ] && [ "$p2" -ge "$p1" ]; then echo "PASS restart with other bounds restarts the histogram ($h1 -> $h2), counter goes on ($p1 -> $p2)"; else echo "FAIL restart with other bounds (histogram $h1 -> $h2, counter $p1 -> $p2)"; fail=1; fi

    # external exporter: reads maps of its own ABI, refuses others before any lookup
    local exporter=./install/bin/ros2ebpf-exporter out
    if $exporter --once --pin-root /sys/fs/bpf/ros2ebpf-ci | grep -q 'topic="/chatter"'; then echo "PASS external exporter reads the maps"; else echo "FAIL external exporter"; fail=1; fi
    mkdir -p /sys/fs/bpf/ros2ebpf-ci-abi
    local size
    size=$(${BPFTOOL} -j map show pinned /sys/fs/bpf/ros2ebpf-ci/config | sed -n 's/.*"bytes_value":\([0-9]*\).*/\1/p')
    # config of ABI 1: 160 bytes; then the size of today with another ABI number in the first field
    ${BPFTOOL} map create /sys/fs/bpf/ros2ebpf-ci-abi/config type array key 4 value 160 entries 1 name cfg
    if out=$($exporter --once --pin-root /sys/fs/bpf/ros2ebpf-ci-abi 2>&1); then echo "FAIL exporter accepted a map of another size"; fail=1
    elif echo "$out" | grep -q 'key/value size 4/160'; then echo "PASS exporter refuses a map of another size"; else echo "FAIL exporter, other size: $out"; fail=1; fi
    rm -f /sys/fs/bpf/ros2ebpf-ci-abi/config
    ${BPFTOOL} map create /sys/fs/bpf/ros2ebpf-ci-abi/config type array key 4 value "$size" entries 1 name cfg
    # shellcheck disable=SC2046  # one argument per byte
    ${BPFTOOL} map update pinned /sys/fs/bpf/ros2ebpf-ci-abi/config key 0 0 0 0 value 99 $(yes 0 | head -$((size - 1)))
    if out=$($exporter --once --pin-root /sys/fs/bpf/ros2ebpf-ci-abi 2>&1); then echo "FAIL exporter accepted a map of another ABI"; fail=1
    elif echo "$out" | grep -q 'map ABI 99'; then echo "PASS exporter refuses a map of another ABI"; else echo "FAIL exporter, other ABI: $out"; fail=1; fi
    rm -f /sys/fs/bpf/ros2ebpf-ci-abi/config; rmdir /sys/fs/bpf/ros2ebpf-ci-abi

    stop_daemon
    # only the processes started here: the container shares the host pid namespace
    kill ${DEMO_PIDS} 2>/dev/null || true
    wait 2>/dev/null || true
    if [ "$fail" = 0 ]; then echo "e2e: all checks passed"; return 0; fi
    # the two sides of the action say what they did: the type the client found, the goals of the server
    local log
    for log in /tmp/action_client.log /tmp/action_server.log; do
        echo "--- ${log}"; head -40 ${log} 2>/dev/null || true
    done
    echo "e2e: FAILED"; exit 1
}

function journal_sink () {
    # The daemon log in the systemd journal (#19), with the default `log_sink: auto`. The container
    # has no journald: a datagram socket at the path of the journal's stands in for it and writes
    # every record it receives as one JSON line. Where /run/systemd/journal is the one of the host
    # (the development container of the README), the records go to the real journal, which cannot
    # be read from in here: only what the daemon reports is checked then.
    trap exit_trap ERR
    echo "[${FUNCNAME[0]}]: the daemon log on stderr and in the journal."
    cd ${COLCON_WORKSPACE}
    local ctl="./install/bin/ros2ebpf-ctl -s /tmp/r2e.sock" sock=/run/systemd/journal/socket
    local records=/tmp/journal.jsonl log=/tmp/ros2ebpfd.log fake="" fail=0 before after
    ok() { echo "PASS journal: $1"; }
    ko() { echo "FAIL journal: $1"; fail=1; }
    log_status() { $ctl status | python3 -c "import json, sys; print(json.load(sys.stdin)['log']$1)"; }
    if [ ! -S $sock ]; then
        mkdir -p /run/systemd/journal
        python3 - $sock $records <<'PY' &
import json
import socket
import struct
import sys

s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
s.bind(sys.argv[1])
with open(sys.argv[2], 'w') as out:
    while True:
        d = s.recv(65536)
        rec, p = {}, 0
        while p < len(d):
            nl = d.index(b'\n', p)
            eq = d.find(b'=', p, nl)
            if eq >= 0:                               # FIELD=value\n
                key, val, p = d[p:eq], d[eq + 1:nl], nl + 1
            else:                                     # FIELD\n<le64 length><value>\n
                n = struct.unpack('<Q', d[nl + 1:nl + 9])[0]
                key, val, p = d[p:nl], d[nl + 9:nl + 9 + n], nl + 10 + n
            rec[key.decode()] = val.decode(errors='replace')
        out.write(json.dumps(rec) + '\n')
        out.flush()
PY
        fake=$!
        until [ -S $sock ]; do sleep 0.2; done
    fi

    : > $log                           # this run only: its lines are compared with the records
    start_daemon > /tmp/start.out
    cat /tmp/start.out
    if grep -q "log: ${log}, journal (journalctl -t ros2ebpfd)" /tmp/start.out; then ok "'ros2 ebpf start' says where the log is"; else ko "'ros2 ebpf start' summary"; fi
    if [ "$(log_status "['targets']")" = "['stderr', 'journal']" ]; then ok "status: stderr and journal with log_sink auto"; else ko "status targets $(log_status "['targets']")"; fi
    if ROS2EBPF_SOCKET=/tmp/r2e.sock ros2 ebpf status -v | grep -q 'log: level info, sink auto -> stderr, journal'; then ok "'ros2 ebpf status -v' shows the log line"; else ko "'ros2 ebpf status -v'"; fi
    if [ -z "$fake" ]; then
        echo "SKIP journal: $sock is a real journal, its records cannot be read from this container"
    else
        # one record per line of the log, with the fields `journalctl` selects by
        if python3 - $records <<'PY'
import json
import sys

recs = [json.loads(line) for line in open(sys.argv[1])]
ready = [r for r in recs if r['MESSAGE'].startswith('ready: ')]
assert len(ready) == 1, [r['MESSAGE'] for r in recs]
r = ready[0]
want = {'SYSLOG_IDENTIFIER': 'ros2ebpfd', 'PRIORITY': '6', 'ROS2EBPF_HOST': 'e2e',
        'ROS2EBPF_COMPONENT': 'main', 'CODE_FILE': 'main.c', 'CODE_FUNC': 'main'}
assert {k: r.get(k) for k in want} == want, r
assert r.get('ROS2EBPF_VERSION') and r['CODE_LINE'].isdigit() and 'ROS2EBPF_ROBOT' not in r, r
assert {'main', 'probes', 'control'} <= {x['ROS2EBPF_COMPONENT'] for x in recs}, recs
assert all(x['SYSLOG_IDENTIFIER'] == 'ros2ebpfd' and x['PRIORITY'] in '3467' for x in recs), recs
PY
        then ok "records carry SYSLOG_IDENTIFIER, PRIORITY, CODE_* and ROS2EBPF_* fields"; else ko "fields of the records"; fi
        before=$(grep -c . $log); after=$(grep -c . $records)
        if grep -q ' I ready: ' $log && [ "$before" = "$after" ]; then ok "the same $before lines are on stderr"; else ko "stderr has $before lines, the journal $after records"; fi

        # log_sink: journal on reload: stderr gets nothing more
        echo 'log_sink: journal' >> /tmp/ci.yaml
        $ctl reload > /dev/null
        before=$(grep -c . $log)
        $ctl reset > /dev/null
        sleep 1
        after=$(grep -c . $log)
        if [ "$before" = "$after" ] && grep -q '"MESSAGE": "reset: ' $records && [ "$(log_status "['targets']")" = "['journal']" ]; then
            ok "log_sink journal: the journal alone after a reload"
        else
            ko "log_sink journal (stderr lines $before -> $after, targets $(log_status "['targets']"))"
        fi

        # the journal goes away: nothing is lost, stderr takes the lines and the daemon counts them
        kill $fake; wait $fake 2>/dev/null || true
        $ctl reset > /dev/null
        sleep 1
        if [ "$(grep -c ' I reset: ' $log)" -ge 1 ] && [ "$(log_status "['journal_dropped']")" -ge 1 ]; then
            ok "without the journal the lines go to stderr and are counted ($(log_status "['journal_dropped']"))"
        else
            ko "journal gone (dropped $(log_status "['journal_dropped']"))"
        fi
        rm -f $sock; rmdir /run/systemd/journal 2>/dev/null || true
        sed -i '/^log_sink:/d' /tmp/ci.yaml
    fi
    stop_daemon
    if [ "$fail" = 0 ]; then echo "journal: all checks passed"; else echo "journal: FAILED"; exit 1; fi
}

function topic_statistics () {
    # Topic statistics on a ROS topic (#31): statistics_msgs/msg/MetricsMessage on /statistics, from
    # the node `ros2 run ros2ebpf topic_statistics`. Opt-in: nothing runs and nothing is published
    # until topic_statistics.enabled is true in the configuration, then `ros2 ebpf start` starts the
    # node and it ends with the daemon. The talker publishes at 1 Hz; a second talker in another
    # domain must stay out of the statistics of this one.
    trap exit_trap ERR
    echo "[${FUNCNAME[0]}]: topic statistics on /statistics, opt-in."
    cd ${COLCON_WORKSPACE}
    local bin=${ROS_PREFIX}/lib/demo_nodes_cpp
    # the executable `ros2 run ros2ebpf topic_statistics` runs (ros2run is not built here)
    local node="${COLCON_WORKSPACE}/install/lib/ros2ebpf/topic_statistics --socket /tmp/r2e.sock"
    local cli="ros2 ebpf --socket /tmp/r2e.sock" log=/tmp/ros2ebpf_topic_statistics.log fail=0 pid
    ok() { echo "PASS topic statistics: $1"; }
    ko() { echo "FAIL topic statistics: $1"; fail=1; }
    export ROS_DOMAIN_ID=5
    $bin/talker > /dev/null 2>&1 &
    local nodes=$!
    $bin/listener > /dev/null 2>&1 &
    nodes="$nodes $!"
    ROS_DOMAIN_ID=6 $bin/talker > /dev/null 2>&1 &
    nodes="$nodes $!"
    rm -f $log

    # off by default: no node, no word about it, and the node refuses to run by hand
    start_daemon > /tmp/start.out
    cat /tmp/start.out
    if grep -q 'topic statistics' /tmp/start.out || [ -e $log ]; then ko "off by default"; else ok "off by default: 'ros2 ebpf start' starts no publisher"; fi
    if $cli status -v | grep -q '^  topic statistics: off$'; then ok "'ros2 ebpf status -v' says off"; else ko "'ros2 ebpf status -v' while off"; fi
    if $node > /tmp/statistics.out 2>&1; then
        ko "the node ran without the opt-in"
    elif grep -q 'topic statistics are off' /tmp/statistics.out; then ok "the node refuses to run without the opt-in"; else ko "refusal: $(cat /tmp/statistics.out)"; fi

    # opt in: the configuration, a reload, and `ros2 ebpf start` next to the running daemon
    cat >> /tmp/ci.yaml <<YAML
topic_statistics:
  enabled: true
  publish_period_seconds: 2
  topics: [/chatter, /rosout]
  source_name: [host, domain_id, comm, topic]
YAML
    $cli reload > /dev/null
    if $cli status -v | grep -q "topic statistics: /statistics every 2 s, 2 topic(s), publisher NOT running"; then ok "enabled by a reload, no publisher yet"; else ko "status after the reload"; fi
    start_daemon > /tmp/start.out
    cat /tmp/start.out
    pid=$(sed -n 's/^topic statistics: publisher started (pid \([0-9]*\)), \/statistics every 2 s, 2 topic(s); log: .*/\1/p' /tmp/start.out)
    if grep -q 'ros2ebpfd already running' /tmp/start.out && [ -n "$pid" ] && [ "$(cat /proc/$pid/comm)" = topic_statistic ]; then
        ok "'ros2 ebpf start' starts the publisher next to the running daemon (pid $pid)"
    else
        ko "'ros2 ebpf start' with topic statistics enabled"
    fi
    if $cli status -v | grep -q "topic statistics: /statistics every 2 s, 2 topic(s), publisher pid ${pid:-none}$"; then ok "'ros2 ebpf status -v' shows the publisher"; else ko "status with the publisher"; fi
    start_daemon > /tmp/start.out
    if grep -q "topic statistics: publisher already running (pid ${pid:-none})" /tmp/start.out; then ok "a second start leaves the one publisher"; else ko "second start: $(cat /tmp/start.out)"; fi
    if $node 2>&1 | grep -q "running already (pid ${pid:-none})"; then ok "a second node by hand ends at once"; else ko "second node by hand"; fi

    # what a subscription of /statistics gets: the layout of rclcpp's topic statistics, per window
    if python3 - <<'PY'
import math
import time

import rclpy
from statistics_msgs.msg import MetricsMessage
from statistics_msgs.msg import StatisticDataType as T

rclpy.init()
node = rclpy.create_node('e2e_statistics', start_parameter_services=False, enable_rosout=False)
got = []
node.create_subscription(MetricsMessage, '/statistics', got.append, 100)
end = time.monotonic() + 11
while time.monotonic() < end:
    rclpy.spin_once(node, timeout_sec=0.2)

by_key = {}
for m in got:
    by_key.setdefault((m.measurement_source_name, m.metrics_source), []).append(m)
print({k: len(v) for k, v in by_key.items()})
# the talker and the listener of this domain, one message each per window, and nothing else: not
# the talker of domain 6, not /rosout (excluded by the daemon), not /statistics itself
assert set(by_key) == {('e2e:5:talker:/chatter', 'publish_period'), ('e2e:5:listener:/chatter', 'message_period')}, set(by_key)
order = [T.STATISTICS_DATA_TYPE_AVERAGE, T.STATISTICS_DATA_TYPE_MAXIMUM, T.STATISTICS_DATA_TYPE_MINIMUM,
         T.STATISTICS_DATA_TYPE_SAMPLE_COUNT, T.STATISTICS_DATA_TYPE_STDDEV]
for key, msgs in by_key.items():
    assert 3 <= len(msgs) <= 6, (key, len(msgs))
    for m in msgs:
        assert m.unit == 'ms', m
        assert [s.data_type for s in m.statistics] == order, m
        average, maximum, minimum, count, stddev = [s.data for s in m.statistics]
        window = (m.window_stop.sec - m.window_start.sec) + (m.window_stop.nanosec - m.window_start.nanosec) / 1e9
        assert 1.5 < window < 2.5, (key, window)
        assert 1 <= count <= 3, (key, count)                  # 1 Hz for 2 s
        assert 900 < average < 1100, (key, average)           # the mean interval, in ms
        assert math.isnan(maximum) and math.isnan(minimum) and math.isnan(stddev), m
    stops = [(m.window_stop.sec, m.window_stop.nanosec) for m in msgs]
    starts = [(m.window_start.sec, m.window_start.nanosec) for m in msgs]
    assert starts[1:] == stops[:-1], (key, starts, stops)     # a window starts where the one before ends
PY
    then ok "MetricsMessage on /statistics: period and count of the talker and of the listener, this domain only"; else ko "messages on /statistics"; fi
    # the node is a ROS process like any other: its publisher is in the metrics
    if ./install/bin/ros2ebpf-ctl -s /tmp/r2e.sock metrics | grep -qE "^ros2_rmw_publish_total\{host=\"e2e\",domain_id=\"5\",comm=\"topic_statistic\",topic=\"/statistics\"\} [1-9]"; then
        ok "the publisher of /statistics is counted in the metrics"
    else
        ko "no ros2_rmw_publish_total for /statistics"
    fi

    # switched off by the configuration: the node ends at its next period
    sed -i 's/^  enabled: true$/  enabled: false/' /tmp/ci.yaml
    $cli reload > /dev/null
    sleep 4
    if [ -n "$pid" ] && [ ! -d /proc/$pid ] && grep -q 'stopping: topic_statistics.enabled is false' $log; then ok "disabled by a reload: the publisher ends"; else ko "publisher after enabled: false"; fi
    # and the node ends with its daemon
    sed -i 's/^  enabled: false$/  enabled: true/' /tmp/ci.yaml
    $cli reload > /dev/null
    start_daemon > /tmp/start.out
    pid=$(sed -n 's/^topic statistics: publisher started (pid \([0-9]*\)).*/\1/p' /tmp/start.out)
    $cli stop > /tmp/stop.out
    cat /tmp/stop.out
    if [ -n "$pid" ] && grep -q "topic statistics publisher (pid $pid) stopped" /tmp/stop.out && [ ! -d /proc/$pid ]; then ok "'ros2 ebpf stop' ends the publisher with the daemon"; else ko "'ros2 ebpf stop' with a publisher"; fi

    sed -i '/^topic_statistics:/,$d' /tmp/ci.yaml
    # shellcheck disable=SC2086  # one argument per pid
    kill $nodes 2>/dev/null || true
    wait $nodes 2>/dev/null || true
    if [ "$fail" = 0 ]; then
        echo "topic statistics: all checks passed"
    else
        [ -f $log ] && { echo "--- $log"; tail -20 $log; }
        echo "topic statistics: FAILED"; exit 1
    fi
}

function pid_namespaces () {
    # ROS processes in another pid namespace than the daemon's. `unshare` makes the namespaces, so
    # this needs no container runtime; the relation is the one of a container to its host.
    #   A. daemon in this container's namespace, node in a child of it (--pid host and a container)
    #   B. daemon in a nested namespace (a WSL2 distro, a kind node): a node next to it and a node
    #      in a child of it are counted, a node outside is not
    # One domain per node tells the series apart.
    trap exit_trap ERR
    echo "[${FUNCNAME[0]}]: ROS processes in other pid namespaces than the daemon's."
    cd ${COLCON_WORKSPACE}
    local bin=${ROS_PREFIX}/lib/demo_nodes_cpp
    local ctl=${COLCON_WORKSPACE}/install/bin/ros2ebpf-ctl
    local sock=/tmp/r2e.sock fail=0
    # unshare ignores SIGTERM: kill it with SIGKILL, --kill-child takes the namespace down with it
    local newns="unshare --pid --fork --kill-child --mount-proc"
    m() { $ctl -s $sock metrics; }
    present() {  # present <description> <grep pattern>: within 20 s
        local i
        for i in $(seq 20); do
            if m | grep -qE "$2"; then echo "PASS $1"; return; fi
            sleep 1
        done
        echo "FAIL $1 (pattern: $2)"; fail=1
    }
    absent() {  # absent <description> <grep pattern>: gone within 20 s (or never there)
        local i
        for i in $(seq 20); do
            if ! m | grep -qE "$2"; then echo "PASS $1"; return; fi
            sleep 1
        done
        echo "FAIL $1 (pattern: $2)"; fail=1
    }
    published() { echo "^ros2_rmw_publish_total\{.*domain_id=\"$1\",comm=\"talker\",topic=\"/chatter\"\} [1-9]"; }
    taken() { echo "^ros2_rmw_take_total\{.*domain_id=\"$1\",comm=\"listener\",topic=\"/chatter\"\} [1-9]"; }

    # A. daemon here, nodes in a child namespace (domain 6)
    start_daemon
    ROS_DOMAIN_ID=6 $newns bash -c "$bin/listener & $bin/talker & wait" > /dev/null 2>&1 &
    local child=$!
    present "child namespace: talker counted"   "$(published 6)"
    present "child namespace: listener counted" "$(taken 6)"
    # the pid must be the daemon's number for the process, not the one inside the child namespace
    local pid outer inner
    pid=$(m | sed -n 's/^ros2_process_info{.*comm="talker",pid="\([0-9]*\)",domain_id="6".*/\1/p' | head -1)
    read -r outer inner <<< "$(awk '/^NSpid:/ {print $(NF-1), $NF}' /proc/${pid:-none}/status 2>/dev/null)" || true
    if [ -n "$pid" ] && [ "$(cat /proc/$pid/comm)" = talker ] && [ "$outer" = "$pid" ] && [ "$inner" != "$pid" ]; then
        echo "PASS child namespace: pid is the daemon's ($pid, $inner inside)"
    else
        echo "FAIL child namespace: pid '$pid' (NSpid: '$outer' '$inner')"; fail=1
    fi
    kill -KILL $child; wait $child 2>/dev/null || true
    # the exit must be seen by the BPF program: the periodic /proc scan would hide a missed event
    sleep 2
    if m | grep -q 'domain_id="6"'; then echo "FAIL child namespace: exit not swept"; fail=1; else echo "PASS child namespace: exit swept"; fi
    stop_daemon

    # B. daemon in a nested namespace, with its own pins: node next to it (domain 7), node in a
    # child (domain 9), node outside (domain 8)
    sock=/tmp/r2e-ns.sock
    sed -e "s|/tmp/r2e.sock|$sock|" -e 's|ros2ebpf-ci|ros2ebpf-ci-ns|' /tmp/ci.yaml > /tmp/ci-ns.yaml
    $newns bash -c "
        $(pwd)/install/bin/ros2ebpfd -c /tmp/ci-ns.yaml > /tmp/ros2ebpfd-ns.log 2>&1 &
        until $ctl -s $sock status -q 2> /dev/null; do sleep 0.5; done
        ROS_DOMAIN_ID=7 $bin/talker &
        ROS_DOMAIN_ID=9 $newns $bin/talker &
        wait" > /dev/null 2>&1 &
    local nested=$!
    ROS_DOMAIN_ID=8 $bin/talker > /dev/null 2>&1 &
    local outside=$!
    present "nested daemon: talker of its own namespace counted" "$(published 7)"
    present "nested daemon: talker of a child namespace counted" "$(published 9)"
    sleep 3
    # an uncounted process leaves no endpoint at all, not even an unresolved one. Two talkers, each
    # with /chatter, /rosout and /parameter_events: check by process and by resolve failures.
    absent "nested daemon: talker outside not counted" 'domain_id="8"'
    local procs failures
    procs=$(m | grep -c '^ros2_process_info{' || true)
    failures=$(m | sed -n 's/^ros2ebpf_identity_resolve_failures_total{[^}]*} //p')
    if [ "$procs" = 2 ] && [ "$failures" = 0 ]; then
        echo "PASS nested daemon: 2 processes, no unresolved pid"
    else
        echo "FAIL nested daemon: $procs processes (expected 2), resolve failures '$failures' (expected 0)"; fail=1
    fi
    if kill -0 $outside 2>/dev/null; then echo "PASS nested daemon: outside talker was running"; else echo "FAIL outside talker not running"; fail=1; fi
    kill -KILL $outside $nested; wait $outside $nested 2>/dev/null || true
    rm -rf /sys/fs/bpf/ros2ebpf-ci-ns

    if [ "$fail" = 0 ]; then
        echo "pid namespaces: all checks passed"
    else
        tail -40 /tmp/ros2ebpfd-ns.log
        echo "pid namespaces: FAILED"; exit 1
    fi
}

########
# Main #
########

export DEBIAN_FRONTEND=noninteractive
export COLCON_WORKSPACE=/tmp/colcon_ws
# The nodes of the tests discover each other on this host only: containers on one docker bridge
# (two runs side by side, for two distributions) and the machines of the network would otherwise
# share the domains used here, and a Lyrical client finds the action server of a Jazzy run.
export ROS_AUTOMATIC_DISCOVERY_RANGE=LOCALHOST
# The distribution (#24): the row of the offset table that is checked. rolling is the source
# build of mainline head (ros2.repos of that branch, installed in the workspace); a released
# distribution is its binaries under /opt/ros/<distro>.
export ROS_DISTRO=${ROS2EBPF_CI_DISTRO:-rolling}
case "${ROS_DISTRO}" in
    rolling) export ROS2EBPF_CI_ROS=source ROS_PREFIX=${COLCON_WORKSPACE}/install ;;
    jazzy|lyrical) export ROS2EBPF_CI_ROS=binary ROS_PREFIX=/opt/ros/${ROS_DISTRO} ;;
    *) echo "ROS2EBPF_CI_DISTRO=${ROS_DISTRO}: not a supported distribution (jazzy, lyrical, rolling)"; exit 2 ;;
esac
export ROS2EBPF_PACKAGES="ros2ebpf_exporter ros2ebpf_daemon ros2ebpf_interfaces ros2ebpf"

# mark the working space root directory, so that we can come back anytime with `cd $there`
mark there

# set the trap on error
trap exit_trap ERR

# call functions in sequence
install_prerequisites
setup_colcon_env
install_build_dependencies
build_colcon_package
test_colcon_package
check_rmw_offsets
verify_daemon
end_to_end
journal_sink
topic_statistics
pid_namespaces

exit 0
