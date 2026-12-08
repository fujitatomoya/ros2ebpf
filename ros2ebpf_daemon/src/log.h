/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Daemon log: lines on stderr and / or structured records in the systemd journal.
 *
 * stderr:   2026-12-08T12:00:00Z I message
 * journal:  MESSAGE=message PRIORITY=6 SYSLOG_IDENTIFIER=ros2ebpfd CODE_FILE= CODE_LINE= CODE_FUNC=
 *           ROS2EBPF_COMPONENT= ROS2EBPF_VERSION= ROS2EBPF_HOST= ROS2EBPF_ROBOT=
 *
 * The journal fields are indexed: `journalctl -t ros2ebpfd ROS2EBPF_COMPONENT=probes -p warning`.
 */
#ifndef ROS2EBPF_LOG_H
#define ROS2EBPF_LOG_H

enum log_level { LOG_ERROR = 0, LOG_WARN = 1, LOG_INFO = 2, LOG_DEBUG = 3 };
extern int g_log_level;

/* log_sink of config.yaml */
enum log_sink {
    LOG_SINK_AUTO = 0,     /* stderr, and the journal when its socket is there */
    LOG_SINK_STDERR,
    LOG_SINK_JOURNAL,
    LOG_SINK_BOTH,
};

/* where the lines go once a sink is resolved */
#define LOG_TO_STDERR  1
#define LOG_TO_JOURNAL 2

#define LOG_IDENTIFIER     "ros2ebpfd"                      /* journalctl -t ros2ebpfd */
#define LOG_JOURNAL_SOCKET "/run/systemd/journal/socket"

/* "auto" | "stderr" | "journal" | "both" (case ignored) -> enum log_sink; -1 for anything else. */
int log_sink_parse(const char *s);
const char *log_sink_name(int sink);
const char *log_level_name(int level);

/* Select the sink; returns the LOG_TO_* bits in effect. The journal is dropped from them when its
 * socket cannot be reached, and stderr is then kept whatever was asked: the log always goes
 * somewhere. With `auto`, stderr is dropped when it is the journal already (a systemd unit, see
 * $JOURNAL_STREAM), so that no line is stored twice. Until the first call the log is stderr only. */
int log_set_sink(int sink);
int log_targets(void);

/* Values of the ROS2EBPF_VERSION / ROS2EBPF_HOST / ROS2EBPF_ROBOT journal fields; NULL or "" leaves a
 * field out. */
void log_set_fields(const char *version, const char *host, const char *robot);

/* Another journal socket than LOG_JOURNAL_SOCKET (the tests); takes effect at the next log_set_sink(). */
void log_set_journal_socket(const char *path);
const char *log_journal_socket(void);
/* 0 when the journal is connected (or not asked for), else the -errno of the last attempt. */
int log_journal_error(void);
/* Records the journal did not take (socket gone, journald not reading); those went to stderr instead. */
unsigned long long log_journal_dropped(void);

/* `component` NULL: the file name without its extension (probes.c -> probes). */
void log_write(int level, const char *component, const char *file, int line, const char *func,
               const char *fmt, ...) __attribute__((format(printf, 6, 7)));

#define LOGC(lvl, component, fmt, ...) do {                                                   \
        if ((lvl) <= g_log_level)                                                             \
            log_write((lvl), (component), __FILE__, __LINE__, __func__, fmt, ##__VA_ARGS__);  \
    } while (0)

#define log_error(fmt, ...) LOGC(LOG_ERROR, NULL, fmt, ##__VA_ARGS__)
#define log_warn(fmt, ...)  LOGC(LOG_WARN,  NULL, fmt, ##__VA_ARGS__)
#define log_info(fmt, ...)  LOGC(LOG_INFO,  NULL, fmt, ##__VA_ARGS__)
#define log_debug(fmt, ...) LOGC(LOG_DEBUG, NULL, fmt, ##__VA_ARGS__)

#endif
