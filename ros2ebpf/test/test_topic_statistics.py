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

"""The topic statistics publisher without ROS: window arithmetic, settings, one instance per daemon."""

import math
import os

import pytest

from ros2ebpf import topic_statistics as ts
from ros2ebpf.verb.config import coerce
from ros2ebpf.verb.config import KNOWN_KEYS
from ros2ebpf.verb.status import StatusVerb

MS = 1000 * 1000


def ep(pid, handle, kind, name, count, sum_ms=0, comm='talker', domain_id=5, flags=0):
    return {'pid': pid, 'handle': handle, 'kind': kind, 'name': name, 'rmw': 'rmw_fastrtps_cpp',
            'flags': flags, 'count': count, 'count2': 0, 'seq_gaps': 0, 'seq_lost': 0,
            'period_sum_ns': sum_ms * MS, 'comm': comm, 'domain_id': domain_id}


def snap(*endpoints):
    return {'ts_ns': 0, 'endpoints': list(endpoints)}


def one(entries, source, metric):
    found = [e for e in entries if (e['source'], e['metric']) == (source, metric)]
    assert len(found) == 1, entries
    return found[0]


def sources(entries):
    return sorted(e['source'] for e in entries)


def test_settings():
    assert ts.settings({}) == ts.DEFAULTS and ts.settings(None) == ts.DEFAULTS
    assert ts.settings({})['enabled'] is False                       # opt-in
    assert ts.settings({'topic_statistics': 'x'}) == ts.DEFAULTS     # not a section
    cfg = ts.settings({'topic_statistics': {'enabled': True, 'topics': ['/scan'], 'unknown': 1}})
    assert cfg['enabled'] is True and cfg['topics'] == ['/scan'] and 'unknown' not in cfg
    assert cfg['topic'] == '/statistics' and cfg['publish_period_seconds'] == 10.0
    cfg = ts.settings({})
    cfg['source_name'].append('pid')
    assert ts.DEFAULTS['source_name'] == ['host', 'comm', 'topic']   # the defaults are not shared


def test_describe():
    assert ts.describe(ts.settings({})) == '/statistics every 10 s'
    cfg = ts.settings({'topic_statistics': {'topic': '/robot/statistics', 'publish_period_seconds': 2.5,
                                            'topics': ['/scan', '/odom']}})
    assert ts.describe(cfg) == '/robot/statistics every 2.5 s, 2 topic(s)'


def test_window_of_a_publisher_and_a_subscription():
    # 10 Hz for one second: ten intervals of 100 ms ended in the window, on both sides
    prev = snap(ep(100, 1, 'publisher', '/chatter', 50, 4900),
                ep(200, 2, 'subscription', '/chatter', 40, 3900, comm='listener'))
    cur = snap(ep(100, 1, 'publisher', '/chatter', 60, 5900),
               ep(200, 2, 'subscription', '/chatter', 50, 4901, comm='listener'))
    entries = ts.window_statistics(prev, cur, host='main')
    assert [(e['source'], e['metric']) for e in entries] == [
        ('main:listener:/chatter', 'message_period'), ('main:talker:/chatter', 'publish_period')]
    pub = one(entries, 'main:talker:/chatter', 'publish_period')
    assert pub == {'source': 'main:talker:/chatter', 'metric': 'publish_period', 'unit': 'ms',
                   'average': 100.0, 'sample_count': 10}
    sub = one(entries, 'main:listener:/chatter', 'message_period')
    assert sub['sample_count'] == 10 and sub['average'] == pytest.approx(100.1)


def test_window_without_messages():
    # the endpoint is there and nothing came: a count of zero, and no average
    s = snap(ep(100, 1, 'publisher', '/chatter', 50, 4900))
    (e,) = ts.window_statistics(s, s, host='main')
    assert e['sample_count'] == 0 and math.isnan(e['average'])


def test_window_of_a_new_endpoint():
    # not in the previous read: everything it has is of this window, the first message ends no interval
    cur = snap(ep(100, 1, 'publisher', '/chatter', 4, 300))
    (e,) = ts.window_statistics(snap(), cur, host='main')
    assert e['sample_count'] == 3 and e['average'] == 100.0
    # seen before its first message
    (e,) = ts.window_statistics(snap(ep(100, 1, 'publisher', '/chatter', 0, 0)), cur, host='main')
    assert e['sample_count'] == 3 and e['average'] == 100.0
    # a single message: no interval yet
    (e,) = ts.window_statistics(snap(), snap(ep(100, 1, 'publisher', '/chatter', 1, 0)), host='main')
    assert e['sample_count'] == 0 and math.isnan(e['average'])


def test_window_after_a_reset():
    # `ros2 ebpf reset`: the counters restarted from zero, the delta would be negative
    prev = snap(ep(100, 1, 'publisher', '/chatter', 500, 49900))
    cur = snap(ep(100, 1, 'publisher', '/chatter', 3, 200))
    (e,) = ts.window_statistics(prev, cur, host='main')
    assert e['sample_count'] == 2 and e['average'] == 100.0


def test_window_without_a_usable_sum():
    # the daemon restarted its histograms (other bounds), or does not time the takes: the count
    # stands, the average is not made up
    prev = snap(ep(100, 1, 'publisher', '/chatter', 50, 4900),
                ep(200, 2, 'subscription', '/chatter', 50, 0, comm='listener'))
    cur = snap(ep(100, 1, 'publisher', '/chatter', 60, 200),
               ep(200, 2, 'subscription', '/chatter', 60, 0, comm='listener'))
    entries = ts.window_statistics(prev, cur, host='main')
    assert len(entries) == 2
    for e in entries:
        assert e['sample_count'] == 10 and math.isnan(e['average'])


def test_endpoints_with_one_source_are_one_entry():
    # two talker processes, 10 Hz and 20 Hz: 30 intervals, 2 s of intervals in a second
    prev = snap(ep(100, 1, 'publisher', '/chatter', 10, 900), ep(101, 1, 'publisher', '/chatter', 20, 950))
    cur = snap(ep(100, 1, 'publisher', '/chatter', 20, 1900), ep(101, 1, 'publisher', '/chatter', 40, 1950))
    (e,) = ts.window_statistics(prev, cur, host='main')
    assert e['sample_count'] == 30 and e['average'] == pytest.approx(2000 / 30)
    # with the pid in the name they are two sources
    entries = ts.window_statistics(prev, cur, host='main', source_name=['comm', 'pid', 'topic'])
    assert one(entries, 'talker:100:/chatter', 'publish_period')['average'] == 100.0
    assert one(entries, 'talker:101:/chatter', 'publish_period')['average'] == 50.0
    # a process that publishes and takes one topic: two metrics of one source
    cur = snap(ep(100, 1, 'publisher', '/tf', 5, 400), ep(100, 2, 'subscription', '/tf', 9, 400))
    entries = ts.window_statistics(snap(), cur, source_name=['topic'])
    assert one(entries, '/tf', 'publish_period')['sample_count'] == 4
    assert one(entries, '/tf', 'message_period')['sample_count'] == 8


def test_source_name_fields():
    cur = snap(ep(100, 1, 'publisher', '/chatter', 4, 300, domain_id=7))
    (e,) = ts.window_statistics(snap(), cur, host='main', robot='amr-07',
                                source_name=['robot', 'host', 'domain_id', 'comm', 'pid', 'topic'])
    assert e['source'] == 'amr-07:main:7:talker:100:/chatter'
    (e,) = ts.window_statistics(snap(), cur, host='main', source_name=['topic'])
    assert e['source'] == '/chatter'


def test_what_is_left_out():
    cur = snap(
        ep(100, 1, 'publisher', '/chatter', 4, 300),
        ep(100, 2, 'service', '/add_two_ints', 4),                        # not a topic
        ep(100, 3, 'client', '/add_two_ints', 4),
        ep(100, 4, 'publisher', '/rosout', 4, 300, flags=ts.F_EXCLUDE),   # excluded by the daemon
        ep(300, 5, 'publisher', '/pending', 4, 300, comm=''),             # process not resolved yet
        ep(400, 6, 'publisher', '/other_domain', 4, 300, comm='far', domain_id=9),
        ep(500, 7, 'subscription', '/unknown_domain', 4, 300, comm='blind', domain_id='unknown'),
    )
    everything = ['/chatter', '/other_domain', '/unknown_domain']
    assert sources(ts.window_statistics(snap(), cur, source_name=['topic'])) == everything
    # the domain of the node: other domains are left out, an unknown one stays
    assert sources(ts.window_statistics(snap(), cur, source_name=['topic'], domain_id=5)) == [
        '/chatter', '/unknown_domain']
    assert sources(ts.window_statistics(snap(), cur, source_name=['topic'], domain_id='9')) == [
        '/other_domain', '/unknown_domain']
    # topic_statistics.topics
    assert sources(ts.window_statistics(snap(), cur, source_name=['topic'],
                                        topics=['/chatter', '/add_two_ints', '/nope'])) == ['/chatter']
    assert sources(ts.window_statistics(snap(), cur, source_name=['topic'], topics=[])) == everything
    # the topic the statistics go out on, also when it is asked for
    assert sources(ts.window_statistics(snap(), cur, source_name=['topic'], exclude=['/chatter'],
                                        topics=['/chatter', '/other_domain'])) == ['/other_domain']


def test_publish_gap():
    assert ts.publish_gap(0, 10) == 0
    assert ts.publish_gap(6, 10) == ts.MAX_GAP_SECONDS              # a few messages: 10 ms apart
    assert ts.publish_gap(5000, 10) == pytest.approx(0.001)         # many: over half of the period
    assert 5000 * ts.publish_gap(5000, 1) == pytest.approx(0.5)


def test_one_publisher_per_daemon(tmp_path):
    target = str(tmp_path / 'ctl.sock')
    assert ts.running_publisher(target) is None
    assert ts.wait_gone(target, 0.1) is True
    instance = ts.acquire_instance(target)
    try:
        assert instance is not None
        assert ts.acquire_instance(target) is None                  # the second one is told so
        assert ts.running_publisher(target) == os.getpid()
        assert ts.wait_gone(target, 0.2) is False
        other = ts.acquire_instance(target + '-other')              # another daemon, another publisher
        assert other is not None
        other.close()
        for _ in range(40):                                         # more askers than the queue is long
            assert ts.running_publisher(target) == os.getpid()
            ts.drain(instance)
    finally:
        instance.close()
    assert ts.running_publisher(target) is None                     # nothing is left behind
    # a path longer than a socket address
    long_target = '/' + 'x' * 300 + '/ctl.sock'
    instance = ts.acquire_instance(long_target)
    assert instance is not None and ts.running_publisher(long_target) == os.getpid()
    instance.close()


def test_socket_identity(tmp_path):
    path = tmp_path / 'ctl.sock'
    assert ts.socket_identity(str(path)) is None
    path.write_text('')
    first = ts.socket_identity(str(path))
    assert first is not None and ts.socket_identity(str(path)) == first
    keep = tmp_path / 'keep'                 # holds the inode: the next file at the path has another
    os.link(path, keep)
    path.unlink()
    path.write_text('')
    assert ts.socket_identity(str(path)) != first


def test_publisher_argv():
    argv = ts.publisher_argv('/run/ros2ebpf/control.sock')
    assert argv[-2:] == ['--socket', '/run/ros2ebpf/control.sock']
    # the installed executable, or this interpreter with the module where there is no ament index
    assert os.path.basename(argv[0]) == ts.EXECUTABLE or argv[1:3] == ['-m', 'ros2ebpf.topic_statistics']


def test_main_without_a_daemon(tmp_path, capsys):
    assert ts.main(['--socket', str(tmp_path / 'nope.sock')]) == 1
    assert 'cannot connect' in capsys.readouterr().err


def test_config_keys():
    assert set(k.partition('.')[2] for k in KNOWN_KEYS if k.startswith('topic_statistics.')) == set(ts.DEFAULTS)
    assert coerce('topic_statistics.enabled', 'true') is True
    assert coerce('topic_statistics.publish_period_seconds', '2.5') == 2.5
    assert coerce('topic_statistics.publish_period_seconds', '5') == 5
    assert coerce('topic_statistics.topics', '[/scan, /odom]') == ['/scan', '/odom']
    assert coerce('topic_statistics.source_name', '[comm, topic]') == ['comm', 'topic']
    assert coerce('topic_statistics.topic', '/robot/statistics') == '/robot/statistics'
    for bad in ('fast', 'true', '[1]'):
        with pytest.raises(ValueError):
            coerce('topic_statistics.publish_period_seconds', bad)


def test_status_line(capsys):
    result = {'healthy': True, 'probes': {}, 'topic_statistics': dict(ts.DEFAULTS)}

    def line(publishers=None):
        StatusVerb.print_table({'local': result}, {}, True, publishers)
        return [ln for ln in capsys.readouterr().out.splitlines() if 'topic statistics' in ln]

    assert line() == ['  topic statistics: off']
    assert line({'local': 4242}) == ['  topic statistics: off']
    result['topic_statistics'] = dict(ts.DEFAULTS, enabled=True, publish_period_seconds=2)
    assert line({'local': 4242}) == ['  topic statistics: /statistics every 2 s, publisher pid 4242']
    assert line({'local': None}) == [
        "  topic statistics: /statistics every 2 s, publisher NOT running ('ros2 ebpf start' starts it)"]
    assert line() == ['  topic statistics: /statistics every 2 s']       # a remote daemon: not seen from here
    del result['topic_statistics']                                       # a daemon without the section
    assert line({'local': None}) == []
