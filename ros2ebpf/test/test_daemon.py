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

"""`ros2 ebpf start` / `ros2 ebpf stop` against a fake ros2ebpfd executable (no root, no BPF)."""

import argparse
import os
import stat
import subprocess
import sys
import textwrap

import pytest

from ros2ebpf import daemon
from ros2ebpf import topic_statistics
from ros2ebpf.verb.reset import ResetVerb
from ros2ebpf.verb.start import StartVerb
from ros2ebpf.verb.stop import StopVerb

FAKE_DAEMON = textwrap.dedent('''\
    #!/usr/bin/env python3
    """Fake ros2ebpfd: -c CONFIG, answers status/stop on the socket from the config."""
    import json, os, socket, sys
    args = sys.argv[1:]
    if '--exit' in args:                       # misbehaving daemon: exit at once
        print('boom: cannot load BPF objects', file=sys.stderr)
        sys.exit(int(args[args.index('--exit') + 1]))
    cfg = open(args[args.index('-c') + 1]).read()
    path = [l.split(':', 1)[1].strip() for l in cfg.splitlines() if l.strip().startswith('socket:')][0]
    print(f'I fake ros2ebpfd starting, args={args}', flush=True)
    srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    if os.path.exists(path):
        os.unlink(path)
    srv.bind(path)
    srv.listen(2)
    stop = False
    while not stop:
        conn, _ = srv.accept()
        with conn:
            buf = b''
            while b'\\n' not in buf:
                chunk = conn.recv(65536)
                if not chunk:
                    break
                buf += chunk
            if not buf:
                continue
            req = json.loads(buf.split(b'\\n', 1)[0])
            if req['method'] == 'status':
                result = {'pid': os.getpid(), 'healthy': True, 'probes_attached': 16,
                          'probes_expected': 16, 'shims': [{'path': '/x'}], 'offset_table': 'rolling/x86_64'}
                if 'log_sink: both' in cfg:        # as the real one does with a journal to write to
                    result['log'] = {'level': 'info', 'sink': 'both', 'targets': ['stderr', 'journal'],
                                     'journal_identifier': 'ros2ebpfd', 'journal_dropped': 0}
            elif req['method'] == 'stop':
                result = {'message': 'stopping'}
                stop = True
            elif req['method'] == 'config' and 'topic_statistics:' in cfg:   # a daemon that has the section
                result = {'robot': '', 'topic_statistics': {
                    'enabled': 'enabled: true' in cfg, 'topic': '/statistics',
                    'publish_period_seconds': 2.0, 'topics': [], 'source_name': ['host', 'comm', 'topic']}}
            elif req['method'] == 'reset':
                result = {'message': 'reset: forgot 2 endpoint(s), 1 process(es), 0 udp port(s); '
                                     'counters restart from zero at the next call',
                          'endpoints': 2, 'processes': 1}
            else:
                conn.sendall(json.dumps({'jsonrpc': '2.0', 'id': req['id'],
                                         'error': {'code': -32601, 'message': 'unknown'}}).encode() + b'\\n')
                continue
            conn.sendall(json.dumps({'jsonrpc': '2.0', 'id': req['id'], 'result': result}).encode() + b'\\n')
    os.unlink(path)
    print('I fake ros2ebpfd stopped', flush=True)
''')


@pytest.fixture
def fake(tmp_path):
    """Paths of a fake daemon binary, its config (socket under tmp_path) and a log file."""
    binary = tmp_path / 'ros2ebpfd'
    binary.write_text(FAKE_DAEMON)
    binary.chmod(binary.stat().st_mode | stat.S_IXUSR)
    sock = tmp_path / 'ctl.sock'
    config = tmp_path / 'config.yaml'
    config.write_text(f'control:\n  socket: {sock}\n')
    return argparse.Namespace(binary=str(binary), config=str(config), socket=str(sock),
                              log=str(tmp_path / 'log' / 'ros2ebpfd.log'))


def test_daemon_argv():
    assert daemon.daemon_argv('/b/ros2ebpfd', '/c.yaml', sudo=False) == ['/b/ros2ebpfd', '-c', '/c.yaml']
    assert daemon.daemon_argv('/b/ros2ebpfd', '/c.yaml', 'debug', sudo=True) == \
        ['sudo', '-n', '--', '/b/ros2ebpfd', '-c', '/c.yaml', '--log-level', 'debug']
    assert (daemon.daemon_argv('/b', '/c')[0] == 'sudo') == (os.geteuid() != 0)


def test_default_log_file(monkeypatch, tmp_path):
    monkeypatch.setenv('ROS_LOG_DIR', str(tmp_path))
    assert daemon.default_log_file() == str(tmp_path / 'ros2ebpfd.log')
    monkeypatch.delenv('ROS_LOG_DIR')
    assert daemon.default_log_file().endswith('/.ros/log/ros2ebpfd.log')


def test_find_binary(fake, monkeypatch):
    assert daemon.find_binary(fake.binary) == fake.binary
    monkeypatch.setenv('PATH', os.path.dirname(fake.binary))
    assert daemon.find_binary() == fake.binary
    with pytest.raises(FileNotFoundError):
        daemon.find_binary('/nonexistent/ros2ebpfd')


def test_spawn_status_stop(fake):
    assert daemon.status(fake.socket) is None
    proc = daemon.spawn(daemon.daemon_argv(fake.binary, fake.config, sudo=False), fake.log)
    try:
        st = daemon.wait_ready(proc, fake.socket, timeout=10)
        assert st['pid'] == proc.pid and st['healthy']
        assert os.getsid(proc.pid) != os.getsid(0)          # detached: its own session
        assert daemon.status(fake.socket)['pid'] == proc.pid
        assert daemon.stop(fake.socket, timeout=10) == proc.pid
        assert proc.wait(timeout=10) == 0
        assert daemon.status(fake.socket) is None
        assert daemon.stop(fake.socket) is None              # idempotent
    finally:
        if proc.poll() is None:
            proc.kill()
    log = daemon.tail(fake.log)
    assert 'fake ros2ebpfd starting' in log and 'stopped' in log


def test_spawn_failure(fake):
    proc = daemon.spawn([fake.binary, '-c', fake.config, '--exit', '3'], fake.log)
    with pytest.raises(RuntimeError, match='code 3'):
        daemon.wait_ready(proc, fake.socket, timeout=10)
    assert 'boom' in daemon.tail(fake.log)


def test_wait_ready_timeout(fake):
    proc = subprocess.Popen(['sleep', '5'])
    try:
        with pytest.raises(TimeoutError, match='did not answer'):
            daemon.wait_ready(proc, fake.socket, timeout=0.5)
    finally:
        proc.kill()
        proc.wait()
    assert daemon.tail('/nonexistent/log') == ''


def test_log_places():
    assert daemon.log_places({}, '/l/ros2ebpfd.log') == '/l/ros2ebpfd.log'       # a daemon without `log`
    assert daemon.log_places({'log': {'targets': ['stderr']}}) == 'stderr'
    both = {'log': {'targets': ['stderr', 'journal'], 'journal_identifier': 'ros2ebpfd'}}
    assert daemon.log_places(both, '/l/x.log') == '/l/x.log, journal (journalctl -t ros2ebpfd)'
    assert daemon.log_places({'log': {'targets': ['journal']}}, '/l/x.log') == 'journal (journalctl -t ros2ebpfd)'


def _start_args(fake, **kw):
    ns = argparse.Namespace(socket=fake.socket, config=fake.config, log_level=None,
                            log_file=fake.log, binary=fake.binary, timeout=10.0, no_sudo=True)
    vars(ns).update(kw)
    return ns


def test_start_and_stop_verbs(fake, capsys):
    assert StartVerb().main(args=_start_args(fake)) == 0
    out = capsys.readouterr().out
    assert 'ros2ebpfd started (pid' in out and '16/16 probe links' in out and fake.log in out
    assert out.rstrip().endswith(f'log: {fake.log}')
    assert StartVerb().main(args=_start_args(fake)) == 0
    assert 'already running' in capsys.readouterr().out
    assert StopVerb().main(args=argparse.Namespace(socket=fake.socket, timeout=10.0)) == 0
    assert 'stopped' in capsys.readouterr().out
    assert StopVerb().main(args=argparse.Namespace(socket=fake.socket, timeout=10.0)) == 0
    assert 'not running' in capsys.readouterr().out


def test_start_verb_reports_the_journal(fake, capsys):
    with open(fake.config, 'a') as f:
        f.write('log_sink: both\n')
    assert StartVerb().main(args=_start_args(fake)) == 0
    out = capsys.readouterr().out
    assert out.rstrip().endswith(f'log: {fake.log}, journal (journalctl -t ros2ebpfd)')
    assert StopVerb().main(args=argparse.Namespace(socket=fake.socket, timeout=10.0)) == 0


def test_start_verb_errors(fake, capsys):
    assert StartVerb().main(args=_start_args(fake, binary='/nonexistent/ros2ebpfd')) == 2
    assert 'not found' in capsys.readouterr().err
    assert StartVerb().main(args=_start_args(fake, config='/nonexistent.yaml')) == 2
    assert 'not found' in capsys.readouterr().err
    bad = fake.binary + '-bad'
    with open(bad, 'w') as f:
        f.write('#!/bin/sh\necho "boom" >&2\nexit 3\n')
    os.chmod(bad, 0o755)
    assert StartVerb().main(args=_start_args(fake, binary=bad)) == 1
    err = capsys.readouterr().err
    assert 'exited with code 3' in err and 'boom' in err


# Stands in for the node: no rclpy here. It holds the instance socket of the real one and ends
# with its daemon the same way, by the identity of the control socket.
FAKE_PUBLISHER = textwrap.dedent('''\
    import os, sys, time
    from ros2ebpf import topic_statistics as ts
    sock = sys.argv[sys.argv.index('--socket') + 1]
    if '--broken' in sys.argv:
        sys.exit("ModuleNotFoundError: No module named 'statistics_msgs'")
    instance = ts.acquire_instance(os.path.abspath(sock))
    if instance is None:
        sys.exit(0)
    daemon = ts.socket_identity(sock)
    print('fake publisher up', flush=True)
    while ts.socket_identity(sock) == daemon:
        ts.drain(instance)
        time.sleep(0.05)
    print('fake publisher: ros2ebpfd stopped', flush=True)
''')


@pytest.fixture
def fake_publisher(fake, tmp_path, monkeypatch):
    """`ros2 ebpf start` runs FAKE_PUBLISHER as the topic statistics node; returns its extra argv."""
    script = tmp_path / 'topic_statistics.py'
    script.write_text(FAKE_PUBLISHER)
    package_root = os.path.dirname(os.path.dirname(os.path.abspath(topic_statistics.__file__)))
    monkeypatch.setenv('PYTHONPATH', os.pathsep.join(
        p for p in (package_root, os.environ.get('PYTHONPATH')) if p))
    extra = []
    monkeypatch.setattr(topic_statistics, 'publisher_argv',
                        lambda sock: [sys.executable, str(script), '--socket', sock] + extra)
    with open(fake.config, 'a') as f:
        f.write('topic_statistics:\n  enabled: true\n')
    return extra


def _publisher_log(fake):
    return os.path.join(os.path.dirname(fake.log), topic_statistics.LOG_FILE)


def test_topic_statistics_off_by_default(fake, capsys):
    # the section is there and says nothing about `enabled`: no publisher, no word about it
    with open(fake.config, 'a') as f:
        f.write('topic_statistics:\n  topic: /statistics\n')
    assert StartVerb().main(args=_start_args(fake)) == 0
    try:
        assert 'topic statistics' not in capsys.readouterr().out
        assert topic_statistics.daemon_settings(fake.socket)['enabled'] is False
        assert topic_statistics.running_publisher(fake.socket) is None
        assert not os.path.exists(_publisher_log(fake))
    finally:
        StopVerb().main(args=argparse.Namespace(socket=fake.socket, timeout=10.0))
    out = capsys.readouterr().out
    assert 'stopped' in out and 'topic statistics' not in out


def test_start_and_stop_verbs_with_topic_statistics(fake, fake_publisher, capsys):
    log = _publisher_log(fake)
    assert StartVerb().main(args=_start_args(fake)) == 0
    out = capsys.readouterr().out
    pid = topic_statistics.running_publisher(fake.socket)
    assert pid is not None
    assert f'topic statistics: publisher started (pid {pid}), /statistics every 2 s; log: {log}' in out
    assert os.getsid(pid) != os.getsid(0)                   # detached, like the daemon
    # a second start: neither a second daemon nor a second publisher
    assert StartVerb().main(args=_start_args(fake)) == 0
    out = capsys.readouterr().out
    assert 'ros2ebpfd already running' in out
    assert f'topic statistics: publisher already running (pid {pid})' in out
    assert topic_statistics.running_publisher(fake.socket) == pid
    # the publisher ends with its daemon, and stop waits for that
    assert StopVerb().main(args=argparse.Namespace(socket=fake.socket, timeout=10.0)) == 0
    out = capsys.readouterr().out
    assert f'topic statistics publisher (pid {pid}) stopped' in out
    assert topic_statistics.running_publisher(fake.socket) is None
    assert 'ros2ebpfd stopped' in daemon.tail(log)


def test_start_verb_starts_the_publisher_next_to_a_running_daemon(fake, fake_publisher, capsys):
    # enabled after the daemon was started: `start` again brings the publisher
    with open(fake.config) as f:
        enabled = f.read()
    with open(fake.config, 'w') as f:
        f.write(enabled.replace('enabled: true', 'enabled: false'))
    assert StartVerb().main(args=_start_args(fake)) == 0
    try:
        assert 'topic statistics' not in capsys.readouterr().out
        assert topic_statistics.running_publisher(fake.socket) is None
        # the fake daemon reads its file once: a new one stands in for the reload
        StopVerb().main(args=argparse.Namespace(socket=fake.socket, timeout=10.0))
        with open(fake.config, 'w') as f:
            f.write(enabled)
        proc = daemon.spawn(daemon.daemon_argv(fake.binary, fake.config, sudo=False), fake.log)
        daemon.wait_ready(proc, fake.socket, timeout=10)
        capsys.readouterr()
        assert StartVerb().main(args=_start_args(fake)) == 0
        out = capsys.readouterr().out
        assert 'ros2ebpfd already running' in out and 'topic statistics: publisher started (pid' in out
    finally:
        StopVerb().main(args=argparse.Namespace(socket=fake.socket, timeout=10.0))
    assert topic_statistics.running_publisher(fake.socket) is None


def test_start_verb_when_the_publisher_does_not_start(fake, fake_publisher, capsys):
    fake_publisher.append('--broken')                       # as without statistics_msgs
    assert StartVerb().main(args=_start_args(fake)) == 1
    try:
        captured = capsys.readouterr()
        assert 'ros2ebpfd started (pid' in captured.out     # the daemon is up all the same
        assert 'error: topic statistics: the topic statistics publisher exited with code 1' in captured.err
        assert "No module named 'statistics_msgs'" in captured.err
        assert daemon.status(fake.socket) is not None
    finally:
        StopVerb().main(args=argparse.Namespace(socket=fake.socket, timeout=10.0))


def _reset_args(fake, **kw):
    ns = argparse.Namespace(socket=fake.socket, config=fake.config, host=[], robot=None, no_sudo=True)
    vars(ns).update(kw)
    return ns


def test_pin_root(tmp_path):
    cfg = tmp_path / 'config.yaml'
    assert daemon.pin_root(str(cfg)) == daemon.DEFAULT_PIN_ROOT        # missing file
    cfg.write_text('log_level: info\n')
    assert daemon.pin_root(str(cfg)) == daemon.DEFAULT_PIN_ROOT        # key unset
    cfg.write_text('pin_root: /sys/fs/bpf/other\n')
    assert daemon.pin_root(str(cfg)) == '/sys/fs/bpf/other'


def test_remove_pins(tmp_path):
    pins = tmp_path / 'pins'
    pins.mkdir()
    (pins / 'endpoints').write_text('')
    assert daemon.remove_pins(str(pins), sudo=False) is True
    assert not pins.exists()
    assert daemon.remove_pins(str(pins), sudo=False) is False           # nothing there: not an error
    for bad in ('/', '/sys', 'relative/path'):
        with pytest.raises(ValueError):
            daemon.remove_pins(bad, sudo=False)


def test_reset_verb_with_daemon(fake, capsys):
    assert StartVerb().main(args=_start_args(fake)) == 0
    capsys.readouterr()
    try:
        assert ResetVerb().main(args=_reset_args(fake)) == 0
        out = capsys.readouterr().out
        assert 'forgot 2 endpoint(s), 1 process(es)' in out
    finally:
        StopVerb().main(args=argparse.Namespace(socket=fake.socket, timeout=10.0))


def test_reset_verb_without_daemon(fake, tmp_path, capsys):
    pins = tmp_path / 'pins'
    pins.mkdir()
    (pins / 'endpoints').write_text('')
    cfg = tmp_path / 'reset.yaml'
    cfg.write_text(f'pin_root: {pins}\n')
    assert daemon.status(fake.socket) is None
    assert ResetVerb().main(args=_reset_args(fake, config=str(cfg))) == 0
    out = capsys.readouterr().out
    assert 'not running' in out and f'removed the pinned maps under {pins}' in out
    assert not pins.exists()
    assert ResetVerb().main(args=_reset_args(fake, config=str(cfg))) == 0
    assert 'nothing pinned' in capsys.readouterr().out
    # --host selects remote targets only: no local fallback, the connection error is reported
    assert ResetVerb().main(args=_reset_args(fake, host=[f'unix://{fake.socket}'])) == 1
    assert 'error' in capsys.readouterr().err
