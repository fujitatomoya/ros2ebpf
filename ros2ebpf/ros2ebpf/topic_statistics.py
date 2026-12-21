# Copyright 2026 Tomoya Fujita
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

"""
Topic statistics on a ROS topic: ``statistics_msgs/msg/MetricsMessage`` on ``/statistics``.

The interface rclcpp's topic statistics published until ros2/rclcpp#3203, filled from the
counters of ``ros2ebpfd``. Opt-in: nothing is published unless ``topic_statistics.enabled`` is
true in the configuration of the daemon.

``ros2ebpfd`` is not a ROS node, and stays so. The publisher is this node, a process of its own
(``ros2 run ros2ebpf topic_statistics``, started by ``ros2 ebpf start`` when the configuration
asks for it) that reads the daemon over its control protocol once per period and ends with it.

Everything above ``main`` except the ``Publisher`` class runs without ROS: the window
arithmetic and the lifecycle are unit tested on hosts that have no rclpy.
"""

import argparse
import hashlib
import math
import os
import socket
import struct
import subprocess
import sys
import time

from ros2ebpf.api import client_for_host
from ros2ebpf.api import ConnectError
from ros2ebpf.api import DEFAULT_SOCKET
from ros2ebpf.api import RpcError
from ros2ebpf.api import UnixClient

NODE_NAME = 'ros2ebpf_topic_statistics'
EXECUTABLE = 'topic_statistics'
LOG_FILE = 'ros2ebpf_topic_statistics.log'

# the defaults of the daemon (config.c), for a daemon that does not report the section
DEFAULTS = {
    'enabled': False,
    'topic': '/statistics',
    'publish_period_seconds': 10.0,
    'topics': [],
    'source_name': ['host', 'comm', 'topic'],
}

# metrics_source by endpoint kind. `message_period` is the name rclcpp's topic statistics used
# for the period of the messages a subscription received; the publisher side is ours.
METRICS = {'publisher': 'publish_period', 'subscription': 'message_period'}
UNIT = 'ms'

F_EXCLUDE = 1                # ROS2EBPF_F_EXCLUDE: a tombstone, never counted
POLL_SECONDS = 0.25          # how often the publisher looks whether its daemon is still there
MAX_GAP_SECONDS = 0.01       # between two messages of one window


def settings(config):
    """Return the ``topic_statistics`` section of a ``config`` result, defaults filled in."""
    out = {k: (list(v) if isinstance(v, list) else v) for k, v in DEFAULTS.items()}
    section = (config or {}).get('topic_statistics')
    if isinstance(section, dict):
        out.update({k: v for k, v in section.items() if k in DEFAULTS and v is not None})
    return out


def describe(cfg):
    """One line for ``ros2 ebpf start`` and ``ros2 ebpf status -v``: where and how often."""
    topics = cfg['topics']
    return (f"{cfg['topic']} every {cfg['publish_period_seconds']:g} s"
            + (f", {len(topics)} topic(s)" if topics else ''))


def window_statistics(prev, cur, *, host='', robot='', source_name=('host', 'comm', 'topic'),
                      topics=(), domain_id=None, exclude=()):
    """
    Statistics of one window: what happened between two ``snapshot`` results of the daemon.

    One entry per measurement source and metric, sorted: ``{'source', 'metric', 'unit',
    'average', 'sample_count'}``. The source is the values of the ``source_name`` fields of an
    endpoint joined by ``:``, and endpoints with the same source are one entry, as endpoints
    with the same labels are one series for the exporter. The metric is ``publish_period`` for
    publishers and ``message_period`` for subscriptions: ``sample_count`` intervals between
    consecutive publishes (takes) of one endpoint ended in the window, ``average`` is their mean
    in milliseconds, NaN when there is none.

    Left out: services, topics the daemon excludes, endpoints whose process is not resolved
    yet, topics not in ``topics`` (when given), the topics in ``exclude`` (the one the
    statistics go out on), and endpoints of another domain than ``domain_id`` (when given; an
    endpoint whose domain is unknown stays in).
    """
    before = {(e['pid'], e['handle']): e for e in prev['endpoints']}
    wanted = set(topics or ())
    unwanted = set(exclude or ())
    groups = {}
    for e in cur['endpoints']:
        metric = METRICS.get(e.get('kind'))
        if metric is None or e.get('flags', 0) & F_EXCLUDE or not e.get('comm'):
            continue
        if e['name'] in unwanted or (wanted and e['name'] not in wanted):
            continue
        domain = e.get('domain_id')
        if domain_id is not None and domain != 'unknown' and str(domain) != str(domain_id):
            continue
        count, total = e['count'], e.get('period_sum_ns', 0)
        old = before.get((e['pid'], e['handle']))
        if old is not None and 0 < old['count'] <= count:
            samples = count - old['count']
            sum_ns = total - old.get('period_sum_ns', 0)
        else:
            # first seen in this window, or counted again from zero (`ros2 ebpf reset`): all it
            # has is of this window, and its first message ended no interval
            samples = max(count - 1, 0)
            sum_ns = total
        fields = {'host': host, 'robot': robot, 'domain_id': domain, 'comm': e['comm'],
                  'pid': e['pid'], 'topic': e['name']}
        source = ':'.join(str(fields[f]) for f in source_name)
        g = groups.setdefault((source, metric), {'samples': 0, 'timed': 0, 'sum_ns': 0})
        g['samples'] += samples
        # A sum that did not grow with the count says nothing about this window: the daemon
        # restarted its histograms (a change of their bounds), or it is one that does not time
        # the takes. The count stands, the mean is over the endpoints that have one.
        if samples and sum_ns > 0:
            g['timed'] += samples
            g['sum_ns'] += sum_ns
    return [{
        'source': source, 'metric': metric, 'unit': UNIT,
        'average': g['sum_ns'] / g['timed'] / 1e6 if g['timed'] else math.nan,
        'sample_count': g['samples'],
    } for (source, metric), g in sorted(groups.items())]


def publish_gap(count, period):
    """
    Seconds between two messages of a window with ``count`` messages.

    A window is not sent in one burst: a subscription that keeps the last 10 messages would see
    the end of it only. The messages go out over half of the period at most.
    """
    return min(MAX_GAP_SECONDS, 0.5 * period / count) if count > 0 else 0.0


# ---- one publisher per daemon ------------------------------------------------------------

def instance_address(target):
    """
    Return the abstract unix socket address a publisher of the daemon at ``target`` holds.

    ``target`` is the absolute path of the control socket, or a ``--host`` value. Hashed: an
    address is 107 bytes at most, a path can be longer.
    """
    return '\0ros2ebpf-topic-statistics-' + hashlib.sha256(target.encode()).hexdigest()[:32]


def acquire_instance(target):
    """
    Become the publisher of the daemon at ``target`` (its control socket, or a ``--host`` value).

    Returns the listening socket to keep, or None when there is a publisher already. The socket
    is in the abstract namespace: nothing is left behind when the process ends, however it ends.
    """
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM | socket.SOCK_CLOEXEC)
    try:
        s.bind(instance_address(target))
        s.listen(16)
    except OSError:
        s.close()
        return None
    s.setblocking(False)
    return s


def running_publisher(target):
    """Return the pid of the publisher of the daemon at ``target``, or None when there is none."""
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM | socket.SOCK_CLOEXEC)
    s.settimeout(1)
    try:
        s.connect(instance_address(target))
        cred = s.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, struct.calcsize('3i'))
        return struct.unpack('3i', cred)[0]
    except OSError:
        return None
    finally:
        s.close()


def drain(instance):
    """Take the connections of ``running_publisher`` off the queue of the instance socket."""
    try:
        while True:
            instance.accept()[0].close()
    except OSError:
        pass


def wait_gone(target, timeout):
    """Return True when no publisher of ``target`` is left within ``timeout`` seconds."""
    deadline = time.monotonic() + timeout
    while running_publisher(target) is not None:
        if time.monotonic() > deadline:
            return False
        time.sleep(0.1)
    return True


# ---- started by `ros2 ebpf start` --------------------------------------------------------

def daemon_settings(socket_path):
    """Return the topic statistics settings of the daemon at ``socket_path``, None if it has none."""
    client = UnixClient(socket_path)
    try:
        return settings(client.call('config'))
    except (ConnectError, RpcError):
        return None        # gone, or a daemon without the `config` method
    finally:
        client.close()


def publisher_argv(socket_path):
    """
    Command line of the publisher node for the daemon at ``socket_path``.

    The installed executable (what ``ros2 run ros2ebpf topic_statistics`` runs) when the ament
    index has it, so that the process is called ``topic_statistics`` and not ``python3``.
    """
    argv = [sys.executable, '-m', 'ros2ebpf.topic_statistics']
    try:
        from ament_index_python.packages import get_package_prefix
        script = os.path.join(get_package_prefix('ros2ebpf'), 'lib', 'ros2ebpf', EXECUTABLE)
        if os.access(script, os.X_OK):
            argv = [script]
    except Exception:      # no ament index (unit tests), or the package is not in it
        pass
    return argv + ['--socket', socket_path]


def start_publisher(socket_path, log_file, timeout=15.0, argv=None):
    """
    Start the publisher node detached and wait until it is the publisher of the daemon.

    Returns its pid. Raises RuntimeError when it exits first (rclpy or statistics_msgs missing,
    no ROS environment) and TimeoutError when it does not come up in ``timeout`` seconds.
    """
    os.makedirs(os.path.dirname(log_file) or '.', exist_ok=True)
    with open(log_file, 'ab') as log:
        proc = subprocess.Popen(
            argv or publisher_argv(socket_path), stdin=subprocess.DEVNULL, stdout=log,
            stderr=subprocess.STDOUT, cwd='/', start_new_session=True, close_fds=True)
    deadline = time.monotonic() + timeout
    while True:
        pid = running_publisher(os.path.abspath(socket_path))
        if pid is not None:
            return pid
        rc = proc.poll()
        if rc is not None:
            raise RuntimeError(f'the topic statistics publisher exited with code {rc}')
        if time.monotonic() > deadline:
            proc.terminate()
            raise TimeoutError(f'the topic statistics publisher did not come up within {timeout:g}s')
        time.sleep(0.1)


# ---- the node ----------------------------------------------------------------------------

class Stop(Exception):
    """The publisher ends: its daemon is gone, the configuration says so, or a signal."""


def socket_identity(path):
    """Return what tells the control socket of one daemon from the next one's at the same path."""
    try:
        st = os.stat(path)
    except OSError:
        return None
    return (st.st_dev, st.st_ino, st.st_ctime_ns)


class Publisher:
    """The loop of the node: one window per period, from two reads of the daemon."""

    def __init__(self, client, node, instance, socket_path=None):
        self.client = client
        self.node = node
        self.instance = instance
        self.socket_path = socket_path
        self.daemon = socket_identity(socket_path) if socket_path else None
        self.checked = time.monotonic()
        self.pub = None
        self.topic = None
        self.robot = ''

    def call(self, method):
        """Send one request on a connection of its own: one per period, none kept in between."""
        try:
            return self.client.call(method)
        except ConnectError as e:
            raise Stop(f'ros2ebpfd is gone ({e})')
        finally:
            self.client.close()

    def check(self):
        """Raise Stop when ROS is shut down or the daemon is not the one this node started with."""
        import rclpy
        if not rclpy.ok(context=self.node.context):
            raise Stop('shutdown')
        now = time.monotonic()
        if now - self.checked < POLL_SECONDS:
            return
        self.checked = now
        drain(self.instance)
        if self.socket_path and socket_identity(self.socket_path) != self.daemon:
            raise Stop('ros2ebpfd stopped')

    def sleep(self, seconds):
        deadline = time.monotonic() + seconds
        while True:
            self.check()
            left = deadline - time.monotonic()
            if left <= 0:
                return
            time.sleep(min(left, POLL_SECONDS))

    def configure(self):
        """Read the settings; (re)create the ROS publisher when the topic is new."""
        from rclpy.qos import QoSProfile
        from statistics_msgs.msg import MetricsMessage
        config = self.call('config')
        cfg = settings(config)
        if not cfg['enabled']:
            raise Stop('topic_statistics.enabled is false in the configuration of ros2ebpfd')
        self.robot = config.get('robot', '')
        if cfg['topic'] != self.topic:
            if self.pub is not None:
                self.node.destroy_publisher(self.pub)
            self.pub = self.node.create_publisher(MetricsMessage, cfg['topic'], QoSProfile(depth=100))
            self.topic = cfg['topic']
            self.node.get_logger().info(
                f'publishing statistics_msgs/msg/MetricsMessage on {self.pub.topic_name} '
                f"every {cfg['publish_period_seconds']:g} s, domain {self.node.context.get_domain_id()}")
        return cfg

    def publish(self, entries, start, stop, period):
        from statistics_msgs.msg import MetricsMessage
        from statistics_msgs.msg import StatisticDataPoint
        from statistics_msgs.msg import StatisticDataType
        gap = publish_gap(len(entries), period)
        for e in entries:
            msg = MetricsMessage(measurement_source_name=e['source'], metrics_source=e['metric'],
                                 unit=e['unit'], window_start=start, window_stop=stop)
            # The five data points of rclcpp's topic statistics, in their order. What the probes
            # do not measure is NaN: "no data is available" (StatisticDataPoint.msg).
            for data_type, data in (
                    (StatisticDataType.STATISTICS_DATA_TYPE_AVERAGE, e['average']),
                    (StatisticDataType.STATISTICS_DATA_TYPE_MAXIMUM, math.nan),
                    (StatisticDataType.STATISTICS_DATA_TYPE_MINIMUM, math.nan),
                    (StatisticDataType.STATISTICS_DATA_TYPE_SAMPLE_COUNT, float(e['sample_count'])),
                    (StatisticDataType.STATISTICS_DATA_TYPE_STDDEV, math.nan)):
                msg.statistics.append(StatisticDataPoint(data_type=data_type, data=data))
            self.pub.publish(msg)
            self.sleep(gap)

    def run(self):
        cfg = self.configure()
        host = self.call('status').get('host', '')
        domain_id = self.node.context.get_domain_id()
        clock = self.node.get_clock()
        prev, start = self.call('snapshot'), clock.now().to_msg()
        wake = time.monotonic() + cfg['publish_period_seconds']
        while True:
            self.sleep(wake - time.monotonic())
            cfg = self.configure()
            period = cfg['publish_period_seconds']
            cur, stop = self.call('snapshot'), clock.now().to_msg()
            # Not the statistics topic itself: its publisher is this node, its subscriptions are
            # the readers of the statistics, and its rate is the number of messages below.
            entries = window_statistics(
                prev, cur, host=host, robot=self.robot, source_name=cfg['source_name'],
                topics=cfg['topics'], domain_id=domain_id, exclude=[self.pub.topic_name])
            # the next window starts where this one ends, whatever the time it takes to send it
            wake = max(wake + period, time.monotonic() + 0.5 * period)
            self.publish(entries, start, stop, period)
            prev, start = cur, stop


def main(argv=None):
    parser = argparse.ArgumentParser(
        prog=EXECUTABLE,
        description='Publish the topic statistics of ros2ebpfd as statistics_msgs/msg/MetricsMessage. '
                    'Opt-in: topic_statistics.enabled must be true in the configuration of the daemon '
                    '(ros2 ebpf config set topic_statistics.enabled true); the topic, the period and '
                    'the topics come from there too. `ros2 ebpf start` runs this node when it is.')
    parser.add_argument(
        '--socket', default=os.environ.get('ROS2EBPF_SOCKET', DEFAULT_SOCKET),
        help='Control socket of the local daemon (default: %(default)s)')
    parser.add_argument(
        '--host', metavar='HOST',
        help='The daemon of another host: ssh target (user@host), host:port (http), unix:///path')
    args, ros_args = parser.parse_known_args(argv)
    if args.host and args.host.startswith('unix://'):
        args.socket, args.host = args.host[len('unix://'):], None
    target = args.host or os.path.abspath(args.socket)
    client = client_for_host(args.host) if args.host else UnixClient(args.socket)

    try:
        cfg = settings(client.call('config'))
    except (ConnectError, RpcError) as e:
        print(f'error: {e}', file=sys.stderr)
        return 1
    finally:
        client.close()
    if not cfg['enabled']:
        print('topic statistics are off: set topic_statistics.enabled to true in the configuration of '
              'ros2ebpfd (ros2 ebpf config set topic_statistics.enabled true)', file=sys.stderr)
        return 1

    try:
        import rclpy
        from rclpy.executors import ExternalShutdownException
        import statistics_msgs.msg  # noqa: F401
    except ImportError as e:
        print(f'error: {e}: the topic statistics publisher needs rclpy and statistics_msgs '
              '(source the ROS 2 workspace)', file=sys.stderr)
        return 1

    instance = acquire_instance(target)
    if instance is None:
        print(f'a topic statistics publisher of this daemon is running already '
              f'(pid {running_publisher(target)})', file=sys.stderr)
        return 0

    rclpy.init(args=ros_args)
    # One publisher and nothing else on the graph: no parameter services, no /rosout.
    node = rclpy.create_node(NODE_NAME, start_parameter_services=False, enable_rosout=False)
    rc = 0
    try:
        Publisher(client, node, instance, None if args.host else args.socket).run()
    except Stop as e:
        node.get_logger().info(f'stopping: {e}')
    except (KeyboardInterrupt, ExternalShutdownException):
        pass
    except RpcError as e:
        node.get_logger().error(f'ros2ebpfd: {e}')
        rc = 1
    finally:
        instance.close()
        node.destroy_node()
        rclpy.try_shutdown()
    return rc


if __name__ == '__main__':
    sys.exit(main())
