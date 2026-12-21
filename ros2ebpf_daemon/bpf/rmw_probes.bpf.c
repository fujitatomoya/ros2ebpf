// SPDX-License-Identifier: Apache-2.0
/*
 * ros2ebpf: uprobes on librmw_implementation.so.
 *
 * Every rmw_* entry point receives a public rmw handle as its first argument
 * (rmw_publisher_t, rmw_subscription_t, rmw_client_t, rmw_service_t). The
 * handle starts with `const char *implementation_identifier`, followed by
 * `void *data`, followed by the name pointer; the name offset comes from the
 * `config` map so the per-architecture table in the daemon (src/offsets.c,
 * checked against mainline rmw in CI) decides it.
 *
 * Hot path: one hash lookup + atomic add. Cold path (first sight of a
 * handle): read the identifier and the name from user memory, decide the
 * filter flags, create the entries, and tell the daemon about an unseen pid.
 *
 * Actions: rmw has none, an action is three services and two topics under
 * <action>/_action/. The cold path recognises them by the end of the name
 * (the role), and the service probes do a little more on the send_goal and
 * get_result endpoints: whether the goal was accepted, the status of the
 * result, and the time from the goal request to the result response.
 */
#include "vmlinux_min.h"
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>
#include <bpf/bpf_core_read.h>
#include "ros2ebpf/maps.h"

char LICENSE[] SEC("license") = "Dual BSD/GPL";

#ifndef BPF_UPROBE
#define BPF_UPROBE BPF_KPROBE
#endif
#ifndef BPF_URETPROBE
#define BPF_URETPROBE BPF_KRETPROBE
#endif

/* ---- maps (pinned ones form the exporter contract, see maps.h) ---------- */

struct {
    __uint(type, BPF_MAP_TYPE_ARRAY);
    __uint(max_entries, 1);
    __type(key, __u32);
    __type(value, struct ros2ebpf_config);
    __uint(pinning, LIBBPF_PIN_BY_NAME);
} config SEC(".maps");

struct {
    __uint(type, BPF_MAP_TYPE_HASH);
    __uint(max_entries, ROS2EBPF_MAX_ENDPOINTS);
    __type(key, struct ros2ebpf_endpoint_key);
    __type(value, struct ros2ebpf_endpoint_stats);
    __uint(pinning, LIBBPF_PIN_BY_NAME);
} endpoints SEC(".maps");

struct {
    __uint(type, BPF_MAP_TYPE_HASH);
    __uint(max_entries, ROS2EBPF_MAX_ENDPOINTS);
    __type(key, struct ros2ebpf_endpoint_key);
    __type(value, struct ros2ebpf_endpoint_info);
    __uint(pinning, LIBBPF_PIN_BY_NAME);
} endpoint_info SEC(".maps");

/* Written by the daemon, read by the exporter. BPF never touches it. */
struct {
    __uint(type, BPF_MAP_TYPE_HASH);
    __uint(max_entries, ROS2EBPF_MAX_PIDS);
    __type(key, __u32);
    __type(value, struct ros2ebpf_process_info);
    __uint(pinning, LIBBPF_PIN_BY_NAME);
} processes SEC(".maps");

struct {
    __uint(type, BPF_MAP_TYPE_HASH);
    __uint(max_entries, ROS2EBPF_MAX_FILTERS);
    __type(key, __u64);                 /* ros2ebpf_name_hash(name) */
    __type(value, __u32);               /* ROS2EBPF_F_* */
    __uint(pinning, LIBBPF_PIN_BY_NAME);
} name_filter SEC(".maps");

struct {
    __uint(type, BPF_MAP_TYPE_RINGBUF);
    __uint(max_entries, 256 * 1024);
    __uint(pinning, LIBBPF_PIN_BY_NAME);
} events SEC(".maps");

/* pids already announced through `events`; pinned so a daemon restart does
 * not re-announce every process (their identity is still in `processes`). */
struct {
    __uint(type, BPF_MAP_TYPE_HASH);
    __uint(max_entries, ROS2EBPF_MAX_PIDS);
    __type(key, __u32);
    __type(value, __u8);
    __uint(pinning, LIBBPF_PIN_BY_NAME);
} seen_pids SEC(".maps");

struct {
    __uint(type, BPF_MAP_TYPE_ARRAY);
    __uint(max_entries, ROS2EBPF_SC_COUNT);
    __type(key, __u32);
    __type(value, __u64);
    __uint(pinning, LIBBPF_PIN_BY_NAME);
} self_counters SEC(".maps");

static __always_inline void self_inc(__u32 idx)
{
    __u64 *v = bpf_map_lookup_elem(&self_counters, &idx);
    if (v)
        __sync_fetch_and_add(v, 1);
}

/* entry -> return scratch for the take_* uretprobes, keyed by pid_tgid */
struct take_args {
    __u64 handle;
    __u64 taken_ptr;
    __u64 info_ptr;                       /* rmw_message_info_t (topics) or rmw_service_info_t (services) */
    __u64 msg_ptr;                        /* the request or response (services) */
};

struct {
    __uint(type, BPF_MAP_TYPE_HASH);
    __uint(max_entries, 8192);
    __type(key, __u64);
    __type(value, struct take_args);
} take_args SEC(".maps");

/* entry -> return scratch of rmw_send_request on a get_result client, keyed by pid_tgid */
struct send_args {
    __u64 handle;
    __u64 seq_ptr;                        /* int64_t *sequence_id, filled by the call */
    __u64 t0;                             /* start of the goal the result is requested for */
};

struct {
    __uint(type, BPF_MAP_TYPE_HASH);
    __uint(max_entries, 8192);
    __type(key, __u64);
    __type(value, struct send_args);
} send_args SEC(".maps");

/* The two maps below pair the request that starts a goal with the response that carries its
 * result. They are state of the programs and not pinned: nothing outside reads them, and a goal
 * that is running across a daemon restart is not timed. LRU: a goal without a result (rejected,
 * never asked for, client gone) keeps its entry until it is the oldest. The tgid in the keys is
 * the one of the initial namespace, which never leaves the programs. */
struct goal_key {
    __u32 tgid;
    __u8  server;                         /* one process can hold the client and the server of an action */
    __u8  pad[3];
    __u8  goal_id[ROS2EBPF_GOAL_ID_LEN];
};

struct {
    __uint(type, BPF_MAP_TYPE_LRU_HASH);
    __uint(max_entries, 16384);
    __type(key, struct goal_key);
    __type(value, __u64);                 /* bpf_ktime_get_ns() of the goal request */
} goals SEC(".maps");

struct result_key {
    __u32 tgid;
    __u32 pad;
    __u64 handle;                         /* the get_result client or service */
    __s64 seq;                            /* rmw_request_id_t.sequence_number of the result request */
    __u8  guid[ROS2EBPF_GUID_LEN];        /* rmw_request_id_t.writer_guid on the server, 0 on the client */
};

struct {
    __uint(type, BPF_MAP_TYPE_LRU_HASH);
    __uint(max_entries, 16384);
    __type(key, struct result_key);
    __type(value, __u64);                 /* start of the goal a pending result request is for */
} result_reqs SEC(".maps");

/* Initial value of an endpoint: too large for the stack with the histogram. Read-only on purpose:
 * uprobe programs can be preempted, so a per-CPU scratch value could be overwritten by another task
 * between filling it and inserting it. first_sight() sets flags and kind on the inserted element. */
static const volatile struct ros2ebpf_endpoint_stats zero_stats = {};

/* ---- helpers ------------------------------------------------------------ */

/* The daemon's pid namespace (dev, inode of /proc/self/ns/pid), set before load. Every pid in
 * the maps and events is the one of that namespace, the one the daemon resolves through /proc.
 * bpf_get_current_pid_tgid() gives the pid of the initial namespace instead, which is a
 * different number when the daemon's namespace is a nested one: a WSL2 distro, a node of a kind
 * cluster, a container without host pid.
 * 0/0 keeps the initial-namespace pid: the daemon leaves it so when it runs in the initial
 * namespace itself (bare metal, --pid host, hostPID: true), where that pid is already the right
 * one for every task, containers included, at no extra cost per hit. */
const volatile __u64 pidns_dev = 0;
const volatile __u64 pidns_ino = 0;

/* The kernel's limit on nested pid namespaces (include/linux/pid_namespace.h). */
#define MAX_PID_NS_LEVEL 32

/* Number of `pid` in the daemon's pid namespace, 0 if it has none there. A task has one number in
 * its own namespace and one in each ancestor; numbers[] lists them from the root (0) to the
 * task's own namespace (level). Namespace inodes are unique on nsfs, so the inode is enough. */
static __always_inline __u32 pid_nr_in_daemon_ns(const struct pid *pid)
{
    unsigned int level = BPF_CORE_READ(pid, level);

    for (unsigned int i = 0; i <= MAX_PID_NS_LEVEL; i++) {
        if (i > level)
            break;
        /* explicit stride: the element size is the running kernel's */
        const struct upid *u = (const void *)pid + bpf_core_field_offset(pid->numbers) +
                               i * bpf_core_type_size(struct upid);
        if (BPF_CORE_READ(u, ns, ns.inum) == pidns_ino)
            return BPF_CORE_READ(u, nr);
    }
    return 0;
}

/* Slow path of cur_pid(): the task is not itself in the daemon's namespace. It is in a
 * descendant (a container or pod, seen from a daemon in a nested namespace), or outside (0). */
static __noinline __u32 cur_pid_descendant(void)
{
    struct task_struct *task = (struct task_struct *)bpf_get_current_task();

    return pid_nr_in_daemon_ns(BPF_CORE_READ(task, group_leader, thread_pid));
}

/* The process id (tgid) in the daemon's pid namespace, or 0 for a task that is neither in it nor
 * in one of its descendants (the daemon cannot see it in /proc, so it is not counted).
 * bpf_get_ns_current_pid_tgid() only succeeds for a task whose own namespace is the daemon's. */
static __always_inline __u32 cur_pid(void)
{
    if (!pidns_ino)
        return (__u32)(bpf_get_current_pid_tgid() >> 32);
    struct bpf_pidns_info ns = {};
    if (bpf_get_ns_current_pid_tgid(pidns_dev, pidns_ino, &ns, sizeof(ns)) == 0)
        return ns.tgid;
    return cur_pid_descendant();
}

static __always_inline void announce_pid(__u32 pid, __u64 now)
{
    __u8 one = 1;
    /* BPF_NOEXIST makes the first caller win; others see -EEXIST and skip */
    if (bpf_map_update_elem(&seen_pids, &pid, &one, BPF_NOEXIST) != 0)
        return;
    struct ros2ebpf_event *ev = bpf_ringbuf_reserve(&events, sizeof(*ev), 0);
    if (!ev) {
        self_inc(ROS2EBPF_SC_RINGBUF_FULL);
        return;
    }
    ev->type = ROS2EBPF_EV_NEW_PID;
    ev->pid = pid;
    ev->ts_ns = now;
    bpf_ringbuf_submit(ev, 0);
}

static __always_inline __u32 name_offset(const struct ros2ebpf_config *cfg, __u8 kind)
{
    switch (kind) {
    case ROS2EBPF_KIND_PUBLISHER:    return cfg->name_off_pub;
    case ROS2EBPF_KIND_SUBSCRIPTION: return cfg->name_off_sub;
    case ROS2EBPF_KIND_CLIENT:       return cfg->name_off_client;
    case ROS2EBPF_KIND_SERVICE:      return cfg->name_off_service;
    }
    return 0;
}

/* Does the name at `name` (user memory, `len` characters) end with `suf`, after at least one
 * character? Read again from the process and not from the copy on the stack: a fixed size at a
 * variable address is a helper call, on the stack it would be a variable-offset access. */
static __always_inline int tail_is(const char *name, __u32 len, char *buf, const char *suf, const __u32 slen)
{
    if (len <= slen)
        return 0;
    if (bpf_probe_read_user(buf, slen, name + (len - slen)) != 0)
        return 0;
    for (__u32 i = 0; i < slen; i++)
        if (buf[i] != suf[i])
            return 0;
    return 1;
}
#define TAIL_IS(name, len, buf, suf) tail_is(name, len, buf, suf, sizeof(suf) - 1)

/* The role of an endpoint in an action, from the end of its name: enum ros2ebpf_action_role. */
static __always_inline __u8 action_role(const char *name, __u32 len, __u8 kind)
{
    char buf[ROS2EBPF_SUFFIX_MAX];

    if (kind == ROS2EBPF_KIND_CLIENT || kind == ROS2EBPF_KIND_SERVICE) {
        if (TAIL_IS(name, len, buf, ROS2EBPF_SUFFIX_SEND_GOAL))
            return ROS2EBPF_ROLE_SEND_GOAL;
        if (TAIL_IS(name, len, buf, ROS2EBPF_SUFFIX_GET_RESULT))
            return ROS2EBPF_ROLE_GET_RESULT;
        if (TAIL_IS(name, len, buf, ROS2EBPF_SUFFIX_CANCEL_GOAL))
            return ROS2EBPF_ROLE_CANCEL_GOAL;
    } else {
        if (TAIL_IS(name, len, buf, ROS2EBPF_SUFFIX_FEEDBACK))
            return ROS2EBPF_ROLE_FEEDBACK;
        if (TAIL_IS(name, len, buf, ROS2EBPF_SUFFIX_STATUS))
            return ROS2EBPF_ROLE_STATUS;
    }
    return ROS2EBPF_ROLE_NONE;
}

/* Cold path. Returns the stats entry or NULL. */
static __noinline struct ros2ebpf_endpoint_stats *
first_sight(struct ros2ebpf_endpoint_key *key, __u8 kind, __u64 now)
{
    __u32 zero = 0;
    const struct ros2ebpf_config *cfg = bpf_map_lookup_elem(&config, &zero);
    if (!cfg)
        return NULL;

    struct ros2ebpf_endpoint_info info = {};
    __u32 flags = 0;
    const char *ptr = NULL;

    info.kind = kind;
    info.first_seen_ns = now;

    /* implementation_identifier is always the first field of an rmw handle */
    if (bpf_probe_read_user(&ptr, sizeof(ptr), (void *)key->handle) != 0 ||
        bpf_probe_read_user_str(info.rmw_id, sizeof(info.rmw_id), ptr) < 0) {
        flags |= ROS2EBPF_F_ID_FAIL;
        self_inc(ROS2EBPF_SC_ID_READ_FAIL);
    }

    long n = 0;                               /* length of the name with its NUL */
    ptr = NULL;
    if (bpf_probe_read_user(&ptr, sizeof(ptr),
                            (void *)(key->handle + name_offset(cfg, kind))) != 0 ||
        (n = bpf_probe_read_user_str(info.name, sizeof(info.name), ptr)) <= 0) {
        flags |= ROS2EBPF_F_NAME_FAIL;
        self_inc(ROS2EBPF_SC_NAME_READ_FAIL);
    }

    if (!(flags & ROS2EBPF_F_NAME_FAIL)) {
        __u64 h = ros2ebpf_name_hash(info.name, sizeof(info.name));
        const __u32 *f = bpf_map_lookup_elem(&name_filter, &h);
        flags |= f ? *f : cfg->default_flags;
        info.role = action_role(ptr, (__u32)n - 1, kind);
    }
    info.flags = (__u8)flags;

    bpf_map_update_elem(&endpoint_info, key, &info, BPF_NOEXIST);

    if (bpf_map_update_elem(&endpoints, key, (const void *)&zero_stats, BPF_NOEXIST) != 0) {
        struct ros2ebpf_endpoint_stats *existing = bpf_map_lookup_elem(&endpoints, key);
        if (!existing)
            self_inc(ROS2EBPF_SC_MAP_FULL);
        return existing;
    }

    struct ros2ebpf_endpoint_stats *st = bpf_map_lookup_elem(&endpoints, key);
    if (st) {
        st->flags = flags;
        st->kind = kind;
        st->role = info.role;
    }
    announce_pid(key->pid, now);
    return st;
}

static __always_inline struct ros2ebpf_endpoint_stats *
lookup_or_create(__u64 handle, __u8 kind, __u64 now)
{
    struct ros2ebpf_endpoint_key key = {};
    key.pid = cur_pid();
    if (!key.pid)
        return NULL;
    key.handle = handle;
    struct ros2ebpf_endpoint_stats *st = bpf_map_lookup_elem(&endpoints, &key);
    if (!st)
        st = first_sight(&key, kind, now);
    if (!st || (st->flags & ROS2EBPF_F_EXCLUDE))
        return NULL;
    return st;
}

/* record_interval() bounds the bucket index for the verifier with a mask */
_Static_assert((ROS2EBPF_HIST_BUCKETS & (ROS2EBPF_HIST_BUCKETS - 1)) == 0,
               "ROS2EBPF_HIST_BUCKETS must be a power of two");

/* One sample of `dt` ns in the histogram of an endpoint: `n` finite bounds, bucket n is +Inf. */
static __always_inline void hist_add(struct ros2ebpf_endpoint_stats *st, __u64 dt, const __u64 *bounds, __u32 n)
{
    __sync_fetch_and_add(&st->period_sum_ns, dt);
    if (n > ROS2EBPF_HIST_BUCKETS - 1)
        n = ROS2EBPF_HIST_BUCKETS - 1;
    __u32 b = n; /* +Inf */
    for (__u32 i = 0; i < ROS2EBPF_HIST_BUCKETS - 1; i++) {
        if (i >= n)
            break;
        if (dt <= bounds[i]) {
            b = i;
            break;
        }
    }
    __sync_fetch_and_add(&st->hist[b & (ROS2EBPF_HIST_BUCKETS - 1)], 1);
}

static __always_inline void record_interval(struct ros2ebpf_endpoint_stats *st, __u64 now)
{
    __u64 last = st->last_ns;
    st->last_ns = now;
    if (!last || now <= last)
        return;
    __u32 zero = 0;
    const struct ros2ebpf_config *cfg = bpf_map_lookup_elem(&config, &zero);
    if (!cfg)
        return;
    hist_add(st, now - last, cfg->bounds_ns, cfg->nbuckets);
}

/* ---- publishers --------------------------------------------------------- */

static __always_inline int on_publish(struct pt_regs *ctx)
{
    __u64 now = bpf_ktime_get_ns();
    struct ros2ebpf_endpoint_stats *st =
        lookup_or_create((__u64)PT_REGS_PARM1(ctx), ROS2EBPF_KIND_PUBLISHER, now);
    if (!st)
        return 0;
    __sync_fetch_and_add(&st->count, 1);
    record_interval(st, now);
    return 0;
}

SEC("uprobe/rmw_publish")
int BPF_UPROBE(rmw_publish_enter) { return on_publish(ctx); }

SEC("uprobe/rmw_publish_loaned_message")
int BPF_UPROBE(rmw_publish_loaned_enter) { return on_publish(ctx); }

/* ---- takes (uretprobe: only count when taken == true) ------------------- */

static __always_inline int save_take_args(__u64 handle, __u64 taken_ptr, __u64 info_ptr, __u64 msg_ptr)
{
    __u64 tid = bpf_get_current_pid_tgid();
    struct take_args a = { .handle = handle, .taken_ptr = taken_ptr, .info_ptr = info_ptr, .msg_ptr = msg_ptr };
    bpf_map_update_elem(&take_args, &tid, &a, BPF_ANY);
    return 0;
}

/* rmw_take_with_info(sub, msg, bool *taken, rmw_message_info_t *info, alloc) */
SEC("uprobe/rmw_take_with_info")
int BPF_UPROBE(rmw_take_with_info_enter)
{
    return save_take_args((__u64)PT_REGS_PARM1(ctx), (__u64)PT_REGS_PARM3(ctx),
                          (__u64)PT_REGS_PARM4(ctx), 0);
}

/* Return of a take: the endpoint when the call returned RMW_RET_OK with *taken == true, with the
 * arguments saved at entry in `args` and the time in `now`. NULL otherwise. */
static __always_inline struct ros2ebpf_endpoint_stats *
taken_endpoint(struct pt_regs *ctx, __u8 kind, struct take_args *args, __u64 *now)
{
    __u64 tid = bpf_get_current_pid_tgid();
    struct take_args *a = bpf_map_lookup_elem(&take_args, &tid);
    if (!a)
        return NULL;
    *args = *a;
    bpf_map_delete_elem(&take_args, &tid);

    if ((int)PT_REGS_RC(ctx) != 0)           /* RMW_RET_OK == 0 */
        return NULL;
    bool taken = false;
    if (bpf_probe_read_user(&taken, sizeof(taken), (void *)args->taken_ptr) != 0 || !taken)
        return NULL;

    *now = bpf_ktime_get_ns();
    return lookup_or_create(args->handle, kind, *now);
}

SEC("uretprobe/rmw_take_with_info")
int BPF_URETPROBE(rmw_take_with_info_exit)
{
    struct take_args args;
    __u64 now;
    struct ros2ebpf_endpoint_stats *st = taken_endpoint(ctx, ROS2EBPF_KIND_SUBSCRIPTION, &args, &now);
    if (!st)
        return 0;
    __sync_fetch_and_add(&st->count, 1);
    /* the interval since the previous take of this subscription: the sum only, no histogram */
    __u64 prev = st->last_ns;
    st->last_ns = now;
    if (prev && now > prev)
        __sync_fetch_and_add(&st->period_sum_ns, now - prev);

    if ((st->flags & ROS2EBPF_F_SEQ_GAP) && args.info_ptr) {
        __u32 zero = 0;
        const struct ros2ebpf_config *cfg = bpf_map_lookup_elem(&config, &zero);
        if (!cfg)
            return 0;
        __u64 seq = 0;
        if (bpf_probe_read_user(&seq, sizeof(seq),
                                (void *)(args.info_ptr + cfg->msginfo_off_pubseq)) != 0)
            return 0;
        if (seq == 0xffffffffffffffffull)     /* RMW_MESSAGE_INFO_SEQUENCE_NUMBER_UNSUPPORTED */
            return 0;
        __u64 last = st->last_seq;
        st->last_seq = seq;
        if (last && seq > last + 1) {
            __sync_fetch_and_add(&st->seq_gaps, 1);
            __sync_fetch_and_add(&st->seq_lost, seq - last - 1);
        }
    }
    return 0;
}

/* ---- actions ------------------------------------------------------------ */

/*
 * What the programs know about the messages of an action, from the layout rosidl gives every
 * action (rosidl_parser, definition.Action): the first member of the SendGoal request and of
 * the GetResult request is `goal_id` (unique_identifier_msgs/msg/UUID, 16 bytes), the first
 * member of the SendGoal response is `bool accepted`, and the first member of the GetResult
 * response is `int8 status` (action_msgs/msg/GoalStatus). The C struct and the C++ struct have
 * them at offset 0, so the pointer rmw gets is enough, whatever the client library.
 */

static __always_inline int goal_key_fill(struct goal_key *k, __u64 request, __u8 server)
{
    k->tgid = (__u32)(bpf_get_current_pid_tgid() >> 32);
    k->server = server;
    return bpf_probe_read_user(k->goal_id, sizeof(k->goal_id), (void *)request);
}

/* A SendGoal request went out (client) or came in (server): the goal starts now. */
static __always_inline void goal_begin(__u64 request, __u8 server, __u64 now)
{
    struct goal_key k = {};
    if (goal_key_fill(&k, request, server) == 0)
        bpf_map_update_elem(&goals, &k, &now, BPF_ANY);
}

/* Start of the goal a GetResult request asks for, 0 when this process did not see it start. */
static __always_inline __u64 goal_start(__u64 request, __u8 server)
{
    struct goal_key k = {};
    if (goal_key_fill(&k, request, server) != 0)
        return 0;
    __u64 *t0 = bpf_map_lookup_elem(&goals, &k);
    return t0 ? *t0 : 0;
}

/* A SendGoal response: accepted or rejected. */
static __always_inline void goal_answered(struct ros2ebpf_endpoint_stats *st, __u64 response)
{
    __u8 accepted = 0;
    if (bpf_probe_read_user(&accepted, sizeof(accepted), (void *)response) != 0)
        return;
    __sync_fetch_and_add(&st->action[accepted ? ROS2EBPF_AC_GOAL_ACCEPTED : ROS2EBPF_AC_GOAL_REJECTED], 1);
}

/* A GetResult response: count its status. Returns 1 when the goal reached a final state. */
static __always_inline int result_status(struct ros2ebpf_endpoint_stats *st, __u64 response)
{
    __s8 status = 0;                          /* action_msgs/msg/GoalStatus */
    __u32 idx = ROS2EBPF_AC_RESULT_UNKNOWN;
    if (bpf_probe_read_user(&status, sizeof(status), (void *)response) != 0)
        return 0;
    if (status == 4)
        idx = ROS2EBPF_AC_RESULT_SUCCEEDED;
    else if (status == 5)
        idx = ROS2EBPF_AC_RESULT_CANCELED;
    else if (status == 6)
        idx = ROS2EBPF_AC_RESULT_ABORTED;
    __sync_fetch_and_add(&st->action[idx & (ROS2EBPF_AC_COUNT - 1)], 1);
    return idx != ROS2EBPF_AC_RESULT_UNKNOWN;
}

/* The response to the result request `k`: one sample of the time since the goal request, when
 * the goal reached a final state (a response with another status says nothing about the goal). */
static __always_inline void result_duration(struct ros2ebpf_endpoint_stats *st, const struct result_key *k,
                                            const struct ros2ebpf_config *cfg, __u64 now, int final)
{
    __u64 *t0p = bpf_map_lookup_elem(&result_reqs, k);
    if (!t0p)
        return;
    __u64 t0 = *t0p;
    bpf_map_delete_elem(&result_reqs, k);
    if (final && now > t0)
        hist_add(st, now - t0, cfg->action_bounds_ns, cfg->action_nbuckets);
}

/* ---- services ----------------------------------------------------------- */

/* rmw_send_request(client, request, int64_t *sequence_id) */
SEC("uprobe/rmw_send_request")
int BPF_UPROBE(rmw_send_request_enter)
{
    __u64 now = bpf_ktime_get_ns();
    __u64 handle = (__u64)PT_REGS_PARM1(ctx);
    struct ros2ebpf_endpoint_stats *st = lookup_or_create(handle, ROS2EBPF_KIND_CLIENT, now);
    if (!st)
        return 0;
    __sync_fetch_and_add(&st->count, 1);

    if (st->role == ROS2EBPF_ROLE_SEND_GOAL) {
        goal_begin((__u64)PT_REGS_PARM2(ctx), 0, now);
    } else if (st->role == ROS2EBPF_ROLE_GET_RESULT) {
        /* the response is matched by the sequence number of this request, known at return */
        struct send_args a = { .handle = handle, .seq_ptr = (__u64)PT_REGS_PARM3(ctx) };
        a.t0 = goal_start((__u64)PT_REGS_PARM2(ctx), 0);
        if (a.t0) {
            __u64 tid = bpf_get_current_pid_tgid();
            bpf_map_update_elem(&send_args, &tid, &a, BPF_ANY);
        }
    }
    return 0;
}

SEC("uretprobe/rmw_send_request")
int BPF_URETPROBE(rmw_send_request_exit)
{
    __u64 tid = bpf_get_current_pid_tgid();
    struct send_args *a = bpf_map_lookup_elem(&send_args, &tid);
    if (!a)
        return 0;                            /* not a result request of a goal seen starting */
    struct send_args args = *a;
    bpf_map_delete_elem(&send_args, &tid);

    if ((int)PT_REGS_RC(ctx) != 0)
        return 0;
    struct result_key k = {};
    k.tgid = (__u32)(tid >> 32);
    k.handle = args.handle;
    if (bpf_probe_read_user(&k.seq, sizeof(k.seq), (void *)args.seq_ptr) != 0)
        return 0;
    bpf_map_update_elem(&result_reqs, &k, &args.t0, BPF_ANY);
    return 0;
}

/* rmw_take_response(client, rmw_service_info_t *request_header, response, bool *taken) */
SEC("uprobe/rmw_take_response")
int BPF_UPROBE(rmw_take_response_enter)
{
    return save_take_args((__u64)PT_REGS_PARM1(ctx), (__u64)PT_REGS_PARM4(ctx),
                          (__u64)PT_REGS_PARM2(ctx), (__u64)PT_REGS_PARM3(ctx));
}

SEC("uretprobe/rmw_take_response")
int BPF_URETPROBE(rmw_take_response_exit)
{
    struct take_args args;
    __u64 now;
    struct ros2ebpf_endpoint_stats *st = taken_endpoint(ctx, ROS2EBPF_KIND_CLIENT, &args, &now);
    if (!st)
        return 0;
    __sync_fetch_and_add(&st->count2, 1);

    if (st->role == ROS2EBPF_ROLE_SEND_GOAL) {
        goal_answered(st, args.msg_ptr);
    } else if (st->role == ROS2EBPF_ROLE_GET_RESULT) {
        int final = result_status(st, args.msg_ptr);
        __u32 zero = 0;
        const struct ros2ebpf_config *cfg = bpf_map_lookup_elem(&config, &zero);
        if (!cfg)
            return 0;
        struct result_key k = {};
        k.tgid = (__u32)(bpf_get_current_pid_tgid() >> 32);
        k.handle = args.handle;
        if (bpf_probe_read_user(&k.seq, sizeof(k.seq),
                                (void *)(args.info_ptr + cfg->svcinfo_off_reqid + cfg->reqid_off_seq)) != 0)
            return 0;
        result_duration(st, &k, cfg, now, final);
    }
    return 0;
}

/* The key of a result request on the server: the rmw_request_id_t at `reqid` tells the clients
 * and their requests apart. */
static __always_inline int server_result_key(struct result_key *k, __u64 handle, __u64 reqid,
                                             const struct ros2ebpf_config *cfg)
{
    k->tgid = (__u32)(bpf_get_current_pid_tgid() >> 32);
    k->handle = handle;
    if (bpf_probe_read_user(k->guid, sizeof(k->guid), (void *)reqid) != 0)
        return -1;
    return bpf_probe_read_user(&k->seq, sizeof(k->seq), (void *)(reqid + cfg->reqid_off_seq));
}

/* rmw_take_request(service, rmw_service_info_t *request_header, request, bool *taken) */
SEC("uprobe/rmw_take_request")
int BPF_UPROBE(rmw_take_request_enter)
{
    return save_take_args((__u64)PT_REGS_PARM1(ctx), (__u64)PT_REGS_PARM4(ctx),
                          (__u64)PT_REGS_PARM2(ctx), (__u64)PT_REGS_PARM3(ctx));
}

SEC("uretprobe/rmw_take_request")
int BPF_URETPROBE(rmw_take_request_exit)
{
    struct take_args args;
    __u64 now;
    struct ros2ebpf_endpoint_stats *st = taken_endpoint(ctx, ROS2EBPF_KIND_SERVICE, &args, &now);
    if (!st)
        return 0;
    __sync_fetch_and_add(&st->count, 1);

    if (st->role == ROS2EBPF_ROLE_SEND_GOAL) {
        goal_begin(args.msg_ptr, 1, now);
    } else if (st->role == ROS2EBPF_ROLE_GET_RESULT) {
        /* the server answers when the goal is done: remember which goal this request is for */
        __u64 t0 = goal_start(args.msg_ptr, 1);
        if (!t0)
            return 0;
        __u32 zero = 0;
        const struct ros2ebpf_config *cfg = bpf_map_lookup_elem(&config, &zero);
        if (!cfg)
            return 0;
        struct result_key k = {};
        if (server_result_key(&k, args.handle, args.info_ptr + cfg->svcinfo_off_reqid, cfg) == 0)
            bpf_map_update_elem(&result_reqs, &k, &t0, BPF_ANY);
    }
    return 0;
}

/* rmw_send_response(service, rmw_request_id_t *request_header, response) */
SEC("uprobe/rmw_send_response")
int BPF_UPROBE(rmw_send_response_enter)
{
    __u64 now = bpf_ktime_get_ns();
    __u64 handle = (__u64)PT_REGS_PARM1(ctx);
    struct ros2ebpf_endpoint_stats *st = lookup_or_create(handle, ROS2EBPF_KIND_SERVICE, now);
    if (!st)
        return 0;
    __sync_fetch_and_add(&st->count2, 1);

    if (st->role == ROS2EBPF_ROLE_SEND_GOAL) {
        goal_answered(st, (__u64)PT_REGS_PARM3(ctx));
    } else if (st->role == ROS2EBPF_ROLE_GET_RESULT) {
        int final = result_status(st, (__u64)PT_REGS_PARM3(ctx));
        __u32 zero = 0;
        const struct ros2ebpf_config *cfg = bpf_map_lookup_elem(&config, &zero);
        if (!cfg)
            return 0;
        struct result_key k = {};
        if (server_result_key(&k, handle, (__u64)PT_REGS_PARM2(ctx), cfg) == 0)
            result_duration(st, &k, cfg, now, final);
    }
    return 0;
}

/* ---- cleanup ------------------------------------------------------------ */

/* rmw_destroy_<kind>(rmw_node_t *node, <handle> *h): the handle is the 2nd argument */
static __always_inline int on_destroy(struct pt_regs *ctx)
{
    struct ros2ebpf_endpoint_key key = {};
    key.pid = cur_pid();
    if (!key.pid)
        return 0;
    key.handle = (__u64)PT_REGS_PARM2(ctx);
    bpf_map_delete_elem(&endpoints, &key);
    bpf_map_delete_elem(&endpoint_info, &key);
    return 0;
}

SEC("uprobe/rmw_destroy_publisher")
int BPF_UPROBE(rmw_destroy_publisher_enter) { return on_destroy(ctx); }
SEC("uprobe/rmw_destroy_subscription")
int BPF_UPROBE(rmw_destroy_subscription_enter) { return on_destroy(ctx); }
SEC("uprobe/rmw_destroy_client")
int BPF_UPROBE(rmw_destroy_client_enter) { return on_destroy(ctx); }
SEC("uprobe/rmw_destroy_service")
int BPF_UPROBE(rmw_destroy_service_enter) { return on_destroy(ctx); }

/* Group leader exit: the daemon sweeps every key of this pid out of the maps
 * (iterating a hash map by pid is cheap in user space and free here). */
SEC("tp_btf/sched_process_exit")
int BPF_PROG(sched_process_exit, struct task_struct *p)
{
    /* only the exit of the thread group leader; a task is the leader in every namespace or in none */
    __u64 id = bpf_get_current_pid_tgid();
    if ((__u32)(id >> 32) != (__u32)id)
        return 0;
    __u32 tgid = cur_pid();
    if (!tgid)
        return 0;
    if (bpf_map_delete_elem(&seen_pids, &tgid) != 0)
        return 0;                            /* never produced an endpoint hit */
    struct ros2ebpf_event *ev = bpf_ringbuf_reserve(&events, sizeof(*ev), 0);
    if (!ev) {
        self_inc(ROS2EBPF_SC_RINGBUF_FULL);
        return 0;
    }
    ev->type = ROS2EBPF_EV_EXIT_PID;
    ev->pid = tgid;
    ev->ts_ns = bpf_ktime_get_ns();
    bpf_ringbuf_submit(ev, 0);
    return 0;
}
