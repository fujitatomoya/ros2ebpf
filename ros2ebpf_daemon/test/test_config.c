// SPDX-License-Identifier: Apache-2.0
/* Parses test/config_full.yaml and checks every field; also exercises offsets. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "config.h"
#include "offsets.h"
#include "log.h"

static int fails;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

int main(int argc, char **argv)
{
    const char *dir = argc > 1 ? argv[1] : "test";
    char path[512];
    g_log_level = LOG_WARN;
    snprintf(path, sizeof(path), "%s/config_full.yaml", dir);

    struct config c;
    config_defaults(&c);
    CHECK(c.n_buckets == 31 && c.probe_publish && c.read_environ && c.discover_shims);
    CHECK(c.n_action_buckets == 16 && c.action_buckets[0] == 0.01 && c.action_buckets[15] == 1800);
    CHECK(c.n_exclude == 2 && !strcmp(c.exclude[1], "/rosout"));
    CHECK(c.log_level == LOG_INFO && c.log_sink == LOG_SINK_AUTO);
    /* topic statistics are opt-in */
    CHECK(c.stats_enabled == 0 && !strcmp(c.stats_topic, "/statistics") && c.stats_period == 10);
    CHECK(c.n_stats_topics == 0 && c.n_stats_source == 3 && !strcmp(c.stats_source[0], "host") &&
          !strcmp(c.stats_source[1], "comm") && !strcmp(c.stats_source[2], "topic"));
    CHECK(config_load(&c, path) == 0);
    CHECK(!strcmp(c.host, "main"));
    CHECK(!strcmp(c.robot, "amr-07"));
    CHECK(c.n_shims == 2);
    CHECK(!strcmp(c.shims[0].arch, "x86_64") &&
          !strcmp(c.shims[0].path, "/opt/ros/rolling/lib/librmw_implementation.so"));
    CHECK(!strcmp(c.shims[1].path, "/ws/install/lib/librmw_implementation.so") && !c.shims[1].arch[0]);
    CHECK(c.discover_shims == 0);
    CHECK(c.read_environ == 1 && c.default_domain_id == 3);
    CHECK(c.probe_publish == 1 && c.probe_take == 1 && c.probe_services == 0 && c.probe_udp_drops == 1);
    CHECK(c.n_seq_gap == 2 && !strcmp(c.seq_gap[0], "/lidar/points") && !strcmp(c.seq_gap[1], "/camera/image_raw"));
    CHECK(c.seq_gap_all == 0);
    CHECK(c.n_exclude == 2 && !strcmp(c.exclude[0], "/parameter_events") && !strcmp(c.exclude[1], "/rosout"));
    CHECK(c.n_buckets == 4 && c.buckets[0] == 0.001 && c.buckets[3] == 1.0);
    CHECK(c.n_action_buckets == 3 && c.action_buckets[0] == 0.5 && c.action_buckets[2] == 60);
    CHECK(!strcmp(c.exporter_mode, "external") && !strcmp(c.exporter_listen, "127.0.0.1:9477") && c.rmw_label == 1);
    CHECK(!strcmp(c.control_socket, "/tmp/ctl.sock") && !strcmp(c.control_http, "0.0.0.0:9478"));
    CHECK(!strcmp(c.expectations_file, "/etc/ros2ebpf/exp.yaml"));
    CHECK(!strcmp(c.pin_root, "/sys/fs/bpf/test"));
    CHECK(c.log_level == LOG_DEBUG);
    CHECK(c.log_sink == LOG_SINK_JOURNAL);
    CHECK(c.stats_enabled == 1 && !strcmp(c.stats_topic, "/robot/statistics") && c.stats_period == 2.5);
    CHECK(c.n_stats_topics == 2 && !strcmp(c.stats_topics[0], "/scan") && !strcmp(c.stats_topics[1], "/odom"));
    CHECK(c.n_stats_source == 4 && !strcmp(c.stats_source[0], "robot") && !strcmp(c.stats_source[3], "topic"));

    /* seq_gap: all */
    snprintf(path, sizeof(path), "%s/config_seqall.yaml", dir);
    struct config c2;
    config_defaults(&c2);
    CHECK(config_load(&c2, path) == 0);
    CHECK(c2.seq_gap_all == 1 && c2.n_seq_gap == 0);
    CHECK(c2.n_buckets == 31 && c2.n_action_buckets == 16);  /* defaults kept */
    CHECK(c2.n_exclude == 0);   /* explicit empty list clears the default */
    CHECK(c2.log_sink == LOG_SINK_AUTO);
    CHECK(c2.stats_enabled == 0 && c2.n_stats_topics == 0 && c2.n_stats_source == 3);   /* defaults kept */

    /* invalid */
    snprintf(path, sizeof(path), "%s/config_bad.yaml", dir);
    struct config c3;
    config_defaults(&c3);
    CHECK(config_load(&c3, path) != 0);

    /* topic_statistics: values the publisher could not work with are refused at load */
    static const char *const bad_stats[] = {
        "topic_statistics: {publish_period_seconds: 0}",
        "topic_statistics: {publish_period_seconds: fast}",
        "topic_statistics: {topic: \"\"}",
        "topic_statistics: {source_name: [host, comm]}",          /* no topic */
        "topic_statistics: {source_name: [node, topic]}",         /* unknown field */
        "topic_statistics: {source_name: [topic, comm, topic]}",  /* twice */
        "topic_statistics: {enabled: maybe}",
    };
    static const char *const good_stats[] = {
        "topic_statistics: {enabled: true}",
        "topic_statistics: {source_name: topic, topics: /chatter}",   /* a scalar is a list of one */
        "topic_statistics: {topics: }",
    };
    char tmp[] = "/tmp/ros2ebpf_test_config_XXXXXX";
    int tfd = mkstemp(tmp);
    CHECK(tfd >= 0);
    if (tfd >= 0)
        close(tfd);
    for (size_t i = 0; i < sizeof(bad_stats) / sizeof(bad_stats[0]) + sizeof(good_stats) / sizeof(good_stats[0]); i++) {
        size_t n_bad = sizeof(bad_stats) / sizeof(bad_stats[0]);
        const char *text = i < n_bad ? bad_stats[i] : good_stats[i - n_bad];
        FILE *f = fopen(tmp, "w");
        CHECK(f != NULL);
        if (!f)
            break;
        fprintf(f, "%s\n", text);
        fclose(f);
        struct config c4;
        config_defaults(&c4);
        g_log_level = LOG_ERROR - 1;                 /* the refusals log an error each: expected */
        int rc = config_load(&c4, tmp);
        g_log_level = LOG_WARN;
        if ((rc != 0) != (i < n_bad)) {
            fprintf(stderr, "FAIL %s:%d: '%s' %s\n", __FILE__, __LINE__, text, rc ? "refused" : "accepted");
            fails++;
        }
        if (i == n_bad + 1)
            CHECK(c4.n_stats_source == 1 && !strcmp(c4.stats_source[0], "topic") &&
                  c4.n_stats_topics == 1 && !strcmp(c4.stats_topics[0], "/chatter"));
        if (i == n_bad + 2)
            CHECK(c4.n_stats_topics == 0);
    }
    unlink(tmp);

    CHECK(config_runtime_immutable_changed(&c, &c2) == 1);
    CHECK(config_runtime_immutable_changed(&c, &c) == 0);

    /* offsets: a row per supported distro, on x86_64 and aarch64 */
    static const char *const distros[] = { "jazzy", "lyrical", "rolling" }, *const archs[] = { "x86_64", "aarch64" };
    const struct offset_entry *e;
    for (size_t i = 0; i < sizeof(distros) / sizeof(distros[0]); i++)
        for (size_t j = 0; j < sizeof(archs) / sizeof(archs[0]); j++) {
            e = offsets_lookup(distros[i], archs[j]);
            CHECK(e && e->name_off == 16 && e->msginfo_pubseq == 16 && e->svcinfo_reqid == 16 && e->reqid_seq == 16);
        }
    char supported[64];
    CHECK(!strcmp(offsets_supported(supported, sizeof(supported)), "jazzy, lyrical, rolling"));
    CHECK(!strcmp(offsets_supported(supported, 8), "jazzy, "));        /* truncated, terminated */
    e = offsets_host_default();
    CHECK(e && !strcmp(e->distro, OFFSETS_DEFAULT_DISTRO));
    CHECK(offsets_lookup("humble", "x86_64") == NULL);
    CHECK(offsets_lookup("rolling", "riscv64") == NULL);
    CHECK(offsets_lookup("", "x86_64") == NULL);
    char d[32];
    CHECK(offsets_distro_from_path("/proc/123/root/opt/ros/rolling/lib/librmw_implementation.so", d, sizeof(d)) == 0 && !strcmp(d, "rolling"));
    CHECK(offsets_distro_from_path("/proc/123/root/opt/ros/jazzy/lib/librmw_implementation.so", d, sizeof(d)) == 0 && !strcmp(d, "jazzy"));
    CHECK(offsets_distro_from_path("/opt/ros/humble/lib/librmw_implementation.so", d, sizeof(d)) == 0 && !strcmp(d, "humble"));
    /* a source build: not under /opt/ros, taken for OFFSETS_DEFAULT_DISTRO by the daemon */
    CHECK(offsets_distro_from_path("/ws/install/lib/librmw_implementation.so", d, sizeof(d)) != 0);
    CHECK(offsets_distro_from_path("/usr/lib/librmw_implementation.so", d, sizeof(d)) != 0);
    char missing[256];
    CHECK(offsets_check_shim("/nonexistent.so", missing, sizeof(missing)) != 0);
    CHECK(offsets_check_shim(argv[0], missing, sizeof(missing)) != 0 && strstr(missing, "rmw_publish"));

    if (fails)
        fprintf(stderr, "%d check(s) failed\n", fails);
    else
        printf("test_config: all checks passed\n");
    return fails ? 1 : 0;
}
