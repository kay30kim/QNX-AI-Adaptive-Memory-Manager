/*
 * memgov - RAM policy service for QNX 8.0, as a resource manager at /dev/memgov.
 *
 * Observes:  free RAM (procmgr FREE_MEM triggers + 2 Hz sampling), each process's private memory
 *            (PRIVATE_MEM values and growth triggers), process creation/death (procmgr events).
 * Decides:   with the portable engine in memgov_policy.h (classes, leak detector, pressure levels,
 *            guards).
 * Enforces:  RLIMIT_FREEMEM tiers and RLIMIT_DATA caps with prlimit(), warnings to subscribed
 *            processes with MsgDeliverEvent(), SIGTERM as a last resort.
 * Reports:   NDJSON telemetry (samples, events, decisions) through read() in stream mode, and a
 *            human-readable status through `cat /dev/memgov`.
 * Falls back: a host controller holds a lease (DCMD_MEMGOV_LEASE). When it expires, memgov undoes
 *            the controller's tiers and caps and its own rules decide alone. Every limit in force is
 *            also written to a state file, so a memgov that dies without restoring them (SIGKILL,
 *            crash) is cleaned up by memgov-guard or by the next memgov start.
 *
 * Single-threaded: every input (kernel pulses, timer, client messages) arrives in one dispatch loop,
 * so no locks are needed. Run as root (prlimit() on other processes needs PROCMGR_AID_RLIMIT_PEER).
 *
 * Usage: memgov [-c config] [-i interval_ms] [-n] [-k] [-v] [-p priority] [-s state_file] [-R restart_note]
 *   -n  dry-run: decide and log, but never change a limit, warn or kill
 *   -k  keep the limits memgov set when it exits (default: restore them)
 *   -s  where to keep the list of limits in force (default /dev/shmem/memgov.state; "" for none)
 *   -R  why this memgov was started (memgov-guard says what it recovered from); goes in the start event
 */
struct mg_ocb;
#define IOFUNC_OCB_T struct mg_ocb

#include <dirent.h>
#include <stddef.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/iofunc.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>
#include <sys/procmgr.h>
#include <sys/resource.h>
#include <sys/stat.h>

#include "memgov_api.h"
#include "memgov_policy.h"
#include "memgov_proc.h"
#include "memgov_rules.h"
#include "../common/mg_platform.h"
#include <poll.h>
#include <spawn.h>
#include <sys/wait.h>

#define MAX_PROCS   256
#define MAX_OCBS    64
#define MAX_ACTIONS 64
#define RING_N      256
#define LINE_CAP    8192

enum { CODE_TICK = _PULSE_CODE_MINAVAIL, CODE_FREE, CODE_CREATE, CODE_DEATH, CODE_GROW, CODE_CONTIG };

struct mg_ocb {
    iofunc_ocb_t hdr;
    int stream;
    uint64_t next_seq;
    rcvid_t pending;            /* blocked stream read, 0 if none */
    size_t pending_n;
    int subscribed;
    rcvid_t sub_rcvid;
    struct sigevent sub_ev;
    int sub_pid;
    char sub_name[32];
    char *status;               /* status text for plain reads */
    size_t status_len;
};

struct qslot {                  /* QNX-side state, parallel to procs[] */
    int read_id;                /* PRIVATE_MEM value handle */
    int grow_id;                /* PRIVATE_MEM TRIGGER_UP handle, -1 if none */
    struct sigevent grow_ev;
    uint64_t grow_at;
    int name_checks;            /* re-read the name this many more ticks (fork + exec) */
    uint64_t start_ns;          /* journal identity: start time (0 if unknown) and program name of the */
    char jname[MG_NAME];        /* process a limit was applied to. exec keeps limits but changes both. */
    uint64_t lim_orig[2];       /* soft limit before memgov changed it (MG_LIM_DATA, MG_LIM_FREEMEM) */
    uint64_t lim_applied[2];    /* soft limit memgov has in force, 0 = none */
    uint64_t reclaimable;       /* idle memory the process declared it can release (REPORT "reclaimable") */
    uint32_t rc_id;             /* pending reclaim request to this process (0 = none) */
    uint64_t rc_bytes, rc_deadline;
    uint64_t granted;           /* bytes granted to it, still in force */
    mgr_procx rx;               /* learned rules: which rule patterns match its name, and since when it has it */
};

static dispatch_t *dpp;
static int self_coid = -1;
static mg_config cfg;
static mg_state st;
static mg_proc procs[MAX_PROCS];
static struct qslot qs[MAX_PROCS];
static int nprocs;
static struct mg_ocb *ocbs[MAX_OCBS];
static int free_id = -1;
static uint64_t total_bytes;
static long page_size = 4096;
static int dry_run, verbose, keep_limits;
static unsigned interval_ms = 500;
static int prio = 21;
static uint64_t grow_step = 16 * MG_MIB;
static volatile sig_atomic_t stop_requested;
static uint64_t contig_failures;
static mg_lease lease;
static uint32_t base_tier[MG_NCLASS];
static uint32_t fallbacks;
static const char *state_path = "/dev/shmem/memgov.state";
static uint64_t state_seq;
static const char *restart_note;
static uint64_t governor_start_ns;  /* identity cache: memgov's own start time, read once */
static mgr_set rules;               /* learned rules in force (memgov_rules.h) */
static const char *ruleset_path;    /* the target's own validated ruleset, loaded at start */
static char platform_json[6140];        /* where memgov runs (DCMD_MEMGOV_PLATFORM, hello) */
static char platform_full[6144];        /* the same, for the "platform" event */
static const char *platform_detected = "unknown";
static uint64_t nonce_state;        /* lease nonces */

static char ring[RING_N][LINE_CAP];
static uint32_t ring_len[RING_N];
static uint64_t ring_next = 1;

static resmgr_connect_funcs_t cfuncs;
static resmgr_io_funcs_t iofuncs;
static iofunc_attr_t attr;

/* ---------- small helpers ---------- */

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static uint64_t cpu_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts) == -1) return 0;
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void logf_(const char *fmt, ...) {
    if (!verbose) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stdout, fmt, ap);
    va_end(ap);
    fflush(stdout);
}

typedef struct { char *buf; size_t cap, len; int overflow; } jbuf;

static void jb(jbuf *j, const char *fmt, ...) {
    if (j->overflow) return;
    va_list ap;
    va_start(ap, fmt);
    int r = vsnprintf(j->buf + j->len, j->cap - j->len, fmt, ap);
    va_end(ap);
    if (r < 0 || (size_t)r >= j->cap - j->len) { j->overflow = 1; return; }
    j->len += (size_t)r;
}

static void jb_str(jbuf *j, const char *s) {
    jb(j, "\"");
    for (; *s && !j->overflow; ++s) {
        unsigned char ch = (unsigned char)*s;
        if (ch == '"' || ch == '\\') jb(j, "\\%c", ch);
        else if (ch < 0x20) jb(j, "\\u%04x", ch);
        else jb(j, "%c", ch);
    }
    jb(j, "\"");
}

/* ---------- telemetry ring ---------- */

static uint64_t ring_oldest(void) { return ring_next > RING_N ? ring_next - RING_N : 1; }

static int stream_reply(struct mg_ocb *o, rcvid_t rcvid, size_t nbytes) {
    if (o->next_seq < ring_oldest()) o->next_seq = ring_oldest();
    if (o->next_seq >= ring_next) return 0;
    iov_t iov[32];
    int parts = 0;
    size_t total = 0;
    while (o->next_seq < ring_next && parts < 32) {
        uint32_t idx = (uint32_t)(o->next_seq % RING_N);
        size_t len = ring_len[idx];
        if (total + len > nbytes) {
            if (parts) break;
            len = nbytes;                       /* reader buffer smaller than one record */
        }
        iov[parts].iov_base = ring[idx];
        iov[parts].iov_len = len;
        parts++;
        total += len;
        o->next_seq++;
    }
    MsgReplyv(rcvid, (long)total, iov, (size_t)parts);
    return 1;
}

static void ring_push(const char *line, size_t len) {
    uint32_t idx = (uint32_t)(ring_next % RING_N);
    if (len > LINE_CAP) len = LINE_CAP;
    memcpy(ring[idx], line, len);
    ring_len[idx] = (uint32_t)len;
    ring_next++;
    for (int i = 0; i < MAX_OCBS; ++i) {
        struct mg_ocb *o = ocbs[i];
        if (o && o->stream && o->pending && stream_reply(o, o->pending, o->pending_n)) o->pending = 0;
    }
}

/* Finishes a record started with record_begin(): closes it, or replaces it if it overflowed. */
static void record_end(jbuf *j, const char *type) {
    jb(j, "}\n");
    if (j->overflow) {
        char small[160];
        int n = snprintf(small, sizeof small, "{\"type\":\"overflow\",\"seq\":%llu,\"t_ns\":%llu,\"lost\":\"%s\"}\n",
                         (unsigned long long)ring_next, (unsigned long long)now_ns(), type);
        ring_push(small, (size_t)n);
        return;
    }
    ring_push(j->buf, j->len);
}

static void record_begin(jbuf *j, char *buf, size_t cap, const char *type, uint64_t t) {
    j->buf = buf; j->cap = cap; j->len = 0; j->overflow = 0;
    jb(j, "{\"type\":\"%s\",\"seq\":%llu,\"t_ns\":%llu", type, (unsigned long long)ring_next, (unsigned long long)t);
}

/* ---------- process table ---------- */

static int find_proc(int pid) {
    for (int i = 0; i < nprocs; ++i) if (procs[i].pid == pid) return i;
    return -1;
}

static int read_name(int pid, char *out, size_t n) { return mg_read_name(pid, out, n); }

static int value_read_handle(unsigned type, int sub_id) {
    struct sigevent ev;
    SIGEV_NONE_INIT(&ev);
    return procmgr_value_notify_add(type, sub_id, 0, &ev);
}

static long long value_now(int id) {
    if (id == -1) return -1;
    errno = 0;
    uint64_t v = procmgr_value_current(id);
    return (v == ~(uint64_t)0 && errno) ? -1 : (long long)v;
}

static int make_pulse(struct sigevent *ev, int code, int value, int updateable) {
    SIGEV_PULSE_INT_INIT(ev, self_coid, prio, code, value);
    if (updateable) SIGEV_MAKE_UPDATEABLE(ev);
    return MsgRegisterEvent(ev, SYSMGR_COID);
}

static void disarm_grow(int i) {
    if (qs[i].grow_id != -1) {
        procmgr_event_notify_delete(qs[i].grow_id);
        MsgUnregisterEvent(&qs[i].grow_ev);
        qs[i].grow_id = -1;
    }
}

/* Growth trigger: a pulse as soon as the process's private memory rises grow_step above now. */
static void arm_grow(int i) {
    disarm_grow(i);
    mg_proc *p = &procs[i];
    if (p->protected_ || p->cls == MG_UNMANAGED || p->cls == MG_CRITICAL || p->terminated) return;
    if (make_pulse(&qs[i].grow_ev, CODE_GROW, p->pid, 0) == -1) return;
    qs[i].grow_at = p->priv + grow_step;
    qs[i].grow_id = procmgr_value_notify_add(PROCMGR_VALUE_PRIVATE_MEM | PROCMGR_VALUE_TRIGGER_UP, p->pid, qs[i].grow_at, &qs[i].grow_ev);
    if (qs[i].grow_id == -1) MsgUnregisterEvent(&qs[i].grow_ev);
}

static void emit_proc_event(const char *kind, const mg_proc *p, int pid, const char *extra) {
    char buf[1024];
    jbuf j;
    record_begin(&j, buf, sizeof buf, "event", now_ns());
    jb(&j, ",\"kind\":\"%s\",\"pid\":%d", kind, pid);
    if (p) {
        jb(&j, ",\"name\":");
        jb_str(&j, p->name);
        jb(&j, ",\"class\":\"%s\",\"private\":%llu,\"protected\":%d", mg_class_names[p->cls], (unsigned long long)p->priv, p->protected_);
    }
    if (extra) jb(&j, ",%s", extra);
    record_end(&j, "event");
}

static int add_proc(int pid, uint64_t now, const char *kind) {
    if (find_proc(pid) >= 0 || nprocs >= MAX_PROCS) return -1;
    char name[MG_NAME];
    if (read_name(pid, name, sizeof name) != 0) snprintf(name, sizeof name, "pid-%d", pid);
    int i = nprocs++;
    mg_proc_init(&cfg, &procs[i], pid, name);
    memset(&qs[i], 0, sizeof qs[i]);
    qs[i].start_ns = mg_read_start_ns(pid);
    if (pid == getpid()) { procs[i].protected_ = 1; procs[i].cls = MG_UNMANAGED; }
    qs[i].read_id = value_read_handle(PROCMGR_VALUE_PRIVATE_MEM, pid);
    qs[i].grow_id = -1;
    qs[i].name_checks = 6;
    /* A process that existed before memgov started did not "start" now: learned rules that look for
     * recent starts must not fire for everything memgov finds at boot. */
    qs[i].rx.named_ns = kind && strcmp(kind, "process_create") == 0 ? now : 0;
    qs[i].rx.mask = mgr_mask_for(&rules, procs[i].name);
    long long v = value_now(qs[i].read_id);
    if (v >= 0) mg_hist_push(&procs[i], now, (uint64_t)v);
    if (kind) emit_proc_event(kind, &procs[i], pid, NULL);
    return i;
}

static void save_state(void);

static void remove_proc(int i) {
    disarm_grow(i);
    if (qs[i].read_id != -1) procmgr_event_notify_delete(qs[i].read_id);
    int journaled = qs[i].lim_applied[0] || qs[i].lim_applied[1];
    nprocs--;
    if (i != nprocs) { procs[i] = procs[nprocs]; qs[i] = qs[nprocs]; }
    if (journaled) save_state();
}

/* ---------- enforcement ---------- */

/* Journal of the limits in force (memgov_state.h): written before a limit is applied and after one is
 * restored, alternating between two slots so a write torn by a crash leaves the previous record. */
static void save_state(void) {
    if (dry_run || !state_path) return;
    static mg_state_entry e[MG_STATE_MAX];
    int n = 0;
    for (int i = 0; i < nprocs; ++i)
        for (int k = 0; k < 2 && n < MG_STATE_MAX; ++k) {
            if (!qs[i].lim_applied[k]) continue;
            memset(&e[n], 0, sizeof e[n]);
            e[n].pid = procs[i].pid;
            e[n].start_ns = qs[i].start_ns;
            e[n].kind = k;
            e[n].applied = qs[i].lim_applied[k];
            e[n].orig = qs[i].lim_orig[k];
            snprintf(e[n].name, sizeof e[n].name, "%s", qs[i].jname[0] ? qs[i].jname : procs[i].name);
            n++;
        }
    if (!n) { unlink(state_path); return; }
    static char buf[MG_STATE_SLOT];
    size_t len = mg_state_format(buf, sizeof buf, ++state_seq, e, n);
    if (!len) { logf_("memgov: journal does not fit in %d bytes\n", MG_STATE_SLOT); return; }
    int fd = open(state_path, O_WRONLY | O_CREAT, 0600);
    if (fd == -1) return;
    if (pwrite(fd, buf, len, (off_t)((state_seq + 1) % 2) * MG_STATE_SLOT) != (ssize_t)len) logf_("memgov: short write to %s\n", state_path);
    close(fd);
}

/* Who a limit is applied to, read at that moment: on QNX an exec keeps the PID and the limits but
 * gives the process a new start time, so a start time read at fork would not match later. */
static void refresh_identity(int i) {
    uint64_t t = mg_read_start_ns(procs[i].pid);
    if (t) qs[i].start_ns = t;
    if (mg_read_name(procs[i].pid, qs[i].jname, sizeof qs[i].jname) != 0) snprintf(qs[i].jname, sizeof qs[i].jname, "%s", procs[i].name);
}

/* Sets (value > 0) or restores (value 0) a soft limit memgov owns on procs[i].
 * The soft limit the process had is read before memgov's first change (and again if someone else
 * changed it since). memgov never loosens it: a stricter limit the process already had stays in
 * force, and restoring puts it back exactly, not to unlimited. A new limit is journaled before it is
 * applied; a restored one leaves the journal after. *effective gets the soft limit now in force. */
static int enforce(int i, int kind, uint64_t value, uint64_t *effective) {
    int pid = procs[i].pid, res = mg_lim_resource(kind);
    struct rlimit cur;
    if (prlimit(pid, res, NULL, &cur) == -1) return errno;
    uint64_t now_cur = mg_lim_from(cur.rlim_cur);
    if (!qs[i].lim_applied[kind] || now_cur != qs[i].lim_applied[kind]) qs[i].lim_orig[kind] = now_cur;
    uint64_t orig = qs[i].lim_orig[kind];
    uint64_t target = value ? value : orig;
    if (value && orig != MG_LIM_INF && target > orig) target = orig;
    uint64_t hard = mg_lim_from(cur.rlim_max);
    if (hard != MG_LIM_INF && target > hard) target = hard;
    *effective = target;
    struct rlimit nw = cur;
    nw.rlim_cur = mg_lim_to(target);
    if (value) {
        uint64_t before = qs[i].lim_applied[kind];
        refresh_identity(i);
        qs[i].lim_applied[kind] = target;
        save_state();
        if (prlimit(pid, res, &nw, NULL) == -1) {
            int e = errno;
            qs[i].lim_applied[kind] = before;
            save_state();
            return e;
        }
        return 0;
    }
    if (target != now_cur && prlimit(pid, res, &nw, NULL) == -1) return errno;
    qs[i].lim_applied[kind] = 0;
    save_state();
    return 0;
}

static int notify_subscribers(int level) {
    int n = 0;
    for (int i = 0; i < MAX_OCBS; ++i) {
        struct mg_ocb *o = ocbs[i];
        if (!o || !o->subscribed) continue;
        struct sigevent ev = o->sub_ev;
        if (ev.sigev_notify & SIGEV_FLAG_UPDATEABLE) ev.sigev_value.sival_int = level;
        if (MsgDeliverEvent(o->sub_rcvid, &ev) == 0) n++;
    }
    return n;
}

static const char *errno_name(int e) { return e ? strerror(e) : ""; }

/* Applies one action and records it as a decision. */
static void apply_action(const mg_action *a, const char *source, const char *trigger, uint64_t trigger_ns, const char *why) {
    int err = 0, applied = 0, warned = -1;
    int i = a->pid ? find_proc(a->pid) : -1;
    uint64_t eff = a->new_value;
    if (!dry_run) {
        switch (a->kind) {
        case MG_ACT_TIER:  err = i >= 0 ? enforce(i, MG_LIM_FREEMEM, a->new_value, &eff) : ESRCH; break;
        case MG_ACT_CAP:   err = i >= 0 ? enforce(i, MG_LIM_DATA, a->new_value, &eff) : ESRCH; break;
        case MG_ACT_UNCAP: err = i >= 0 ? enforce(i, MG_LIM_DATA, 0, &eff) : ESRCH; break;
        case MG_ACT_TERM:  err = kill(a->pid, SIGTERM) == -1 ? errno : 0; break;
        case MG_ACT_LEVEL: warned = notify_subscribers(a->level); break;
        }
        applied = err == 0;
    }
    uint64_t done = now_ns();
    char buf[1024];
    jbuf j;
    record_begin(&j, buf, sizeof buf, "decision", done);
    jb(&j, ",\"source\":\"%s\",\"trigger\":\"%s\",\"action\":\"%s\",\"pid\":%d", source, trigger, mg_action_names[a->kind], a->pid);
    if (i >= 0) { jb(&j, ",\"name\":"); jb_str(&j, procs[i].name); jb(&j, ",\"class\":\"%s\"", mg_class_names[procs[i].cls]); }
    if (a->kind == MG_ACT_LEVEL) jb(&j, ",\"old\":\"%s\",\"new\":\"%s\",\"warned\":%d", mg_level_names[a->old_value], mg_level_names[a->new_value], warned);
    else jb(&j, ",\"old\":%llu,\"new\":%llu", (unsigned long long)a->old_value, (unsigned long long)a->new_value);
    /* The soft limit in force differs from the decision: a stricter one the process already had, or
     * (restore) its original limit, which is not "unlimited" when it had one. */
    if (applied && (a->kind == MG_ACT_CAP || a->kind == MG_ACT_TIER || a->kind == MG_ACT_UNCAP) && eff != a->new_value) {
        if (eff == MG_LIM_INF) jb(&j, ",\"effective\":\"unlimited\"");
        else jb(&j, ",\"effective\":%llu", (unsigned long long)eff);
    }
    jb(&j, ",\"reason\":");
    jb_str(&j, why && why[0] ? why : a->reason);
    jb(&j, ",\"applied\":%s,\"dry_run\":%s,\"error\":", applied ? "true" : "false", dry_run ? "true" : "false");
    jb_str(&j, errno_name(err));
    jb(&j, ",\"trigger_t_ns\":%llu,\"latency_ns\":%llu", (unsigned long long)trigger_ns, (unsigned long long)(done - trigger_ns));
    record_end(&j, "decision");
    logf_("[%s] %s pid=%d %llu -> %llu: %s%s%s\n", source, mg_action_names[a->kind], a->pid, (unsigned long long)a->old_value,
          (unsigned long long)a->new_value, why && why[0] ? why : a->reason, err ? " ERROR " : "", errno_name(err));
}

static void run_rules(uint64_t now, const char *trigger, uint64_t trigger_ns) {
    mg_action acts[MAX_ACTIONS];
    int n = mg_decide(&cfg, &st, procs, nprocs, now, acts, MAX_ACTIONS);
    for (int k = 0; k < n; ++k) apply_action(&acts[k], "rules", trigger, trigger_ns, NULL);
    for (int i = 0; i < nprocs; ++i)
        if (qs[i].grow_id == -1) arm_grow(i);
}

/* Undo every limit memgov set, so a stopped memgov leaves processes as it found them. */
static void restore_limits(void) {
    if (dry_run) return;
    if (!keep_limits) {
        for (int i = 0; i < nprocs; ++i)
            for (int k = 0; k < 2; ++k) {
                uint64_t eff;
                if (qs[i].lim_applied[k]) enforce(i, k, 0, &eff);
            }
    }
    if (state_path) unlink(state_path);   /* nothing left for a recovery to undo (or kept on purpose with -k) */
}

/* A previous memgov died with limits in force (its journal is still there): put back each process's
 * original limit, only where memgov's own value is still in force on the same process (same PID,
 * program and start time). Returns how many limits were restored. */
static int recover_stale_limits(uint64_t now) {
    if (dry_run || !state_path) return 0;
    mg_recovery r = mg_recover_journal(state_path);
    if (!r.found && !r.damaged && !r.unreadable) return 0;
    char buf[512];
    jbuf j;
    record_begin(&j, buf, sizeof buf, "event", now);
    jb(&j, ",\"kind\":\"stale_limits_cleared\",\"pid\":0,\"found\":%d,\"cleared\":%d,\"process_gone\":%d,\"changed_since\":%d,"
           "\"failed\":%d,\"damaged_slots\":%d,\"unreadable\":%s,\"path\":",
       r.found, r.restored, r.gone, r.changed, r.failed, r.damaged, r.unreadable ? "true" : "false");
    jb_str(&j, state_path);
    record_end(&j, "event");
    return r.restored;
}

/* ---------- controller lease ---------- */

static void emit_lease_event(const char *kind, const char *reason, uint64_t now, int tiers, int caps) {
    char buf[512];
    jbuf j;
    record_begin(&j, buf, sizeof buf, "event", now);
    jb(&j, ",\"kind\":\"%s\",\"pid\":0,\"holder\":", kind);
    jb_str(&j, lease.holder);
    jb(&j, ",\"mode\":");
    jb_str(&j, lease.mode);
    jb(&j, ",\"lease_ms\":%u,\"held_ms\":%llu,\"renewals\":%llu", lease.ms, (unsigned long long)((now - lease.granted_ns) / MG_MS),
       (unsigned long long)lease.renewals);
    jb(&j, ",\"fenced\":%s,\"epoch\":%llu,\"priority\":%u", lease.fenced ? "true" : "false", (unsigned long long)lease.epoch, lease.priority);
    if (reason) {
        jb(&j, ",\"reason\":");
        jb_str(&j, reason);
        jb(&j, ",\"tiers_reverted\":%d,\"caps_removed\":%d,\"fallbacks\":%u", tiers, caps, fallbacks);
    }
    record_end(&j, "event");
}

static void run_rules(uint64_t now, const char *trigger, uint64_t trigger_ns);

/* The controller is gone (lease expired) or stepped back (released): memgov's rules take over. */
static void lease_fallback(uint64_t now, const char *trigger, const char *reason) {
    mg_action acts[MAX_ACTIONS];
    int tiers = 0;
    int n = mg_fallback(&cfg, base_tier, procs, nprocs, now, acts, MAX_ACTIONS, &tiers);
    fallbacks++;
    emit_lease_event("fallback", reason, now, tiers, n);
    for (int k = 0; k < n; ++k) apply_action(&acts[k], "fallback", trigger, now, NULL);
    run_rules(now, trigger, now);
}

/* A fenced lease is held right now: legacy (token-less) control requests must be refused. */
static int fenced_now(uint64_t now) { return lease.active && lease.fenced && now <= lease.expires_ns; }

/* Lease nonces: unpredictable to other clients (seeded from the kernel's random source). */
static uint64_t next_nonce(void) {
    nonce_state += 0x9e3779b97f4a7c15ull ^ now_ns();
    uint64_t z = nonce_state;
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return (z ^ (z >> 31)) | 1;
}

/* ---------- sampling ---------- */

static void emit_sample(uint64_t now) {
    static char buf[LINE_CAP];
    jbuf j;
    record_begin(&j, buf, sizeof buf, "sample", now);
    int self = find_proc(getpid());
    jb(&j, ",\"total\":%llu,\"free\":%llu,\"level\":\"%s\",\"dry_run\":%s", (unsigned long long)st.total, (unsigned long long)st.free,
       mg_level_names[st.level], dry_run ? "true" : "false");
    jb(&j, ",\"tiers\":{\"normal\":%u,\"background\":%u}", cfg.tier[MG_NORMAL], cfg.tier[MG_BACKGROUND]);
    jb(&j, ",\"governor_start_ns\":%llu", (unsigned long long)governor_start_ns);
    /* A controller joining after startup still needs the actual configured bounds. */
    jb(&j, ",\"config\":{\"tier_bounds\":{\"normal\":[%u,%u],\"background\":[%u,%u]},\"levels_pct_free\":{\"critical_exit\":%u},\"cap_min\":%llu}",
       cfg.tier_min[MG_NORMAL], cfg.tier_max[MG_NORMAL], cfg.tier_min[MG_BACKGROUND], cfg.tier_max[MG_BACKGROUND],
       cfg.crit_exit_pct, (unsigned long long)cfg.cap_min);
    {
        /* totals over every process, so that a reader can account for memory even when the list
         * below is cut short (procs_listed < procs_total) */
        uint64_t priv_total = 0;
        int alive = 0;
        for (int i = 0; i < nprocs; ++i) if (!procs[i].terminated) { priv_total += procs[i].priv; alive++; }
        jb(&j, ",\"private_total\":%llu,\"procs_total\":%d", (unsigned long long)priv_total, alive);
    }
    jb(&j, ",\"memgov\":{\"pid\":%d,\"cpu_ns\":%llu,\"private\":%llu}", (int)getpid(), (unsigned long long)cpu_ns(),
       (unsigned long long)(self >= 0 ? procs[self].priv : 0));
    jb(&j, ",\"control\":{\"lease\":%s,\"holder\":", lease.active ? "true" : "false");
    jb_str(&j, lease.active ? lease.holder : "");
    jb(&j, ",\"mode\":");
    jb_str(&j, lease.active ? lease.mode : "rules");
    jb(&j, ",\"ms_left\":%llu,\"fallbacks\":%u,\"fenced\":%s,\"epoch\":%llu,\"priority\":%u}",
       (unsigned long long)(lease.active && lease.expires_ns > now ? (lease.expires_ns - now) / MG_MS : 0), fallbacks,
       lease.active && lease.fenced ? "true" : "false", (unsigned long long)lease.epoch, lease.active ? lease.priority : 0);
    {
        int act = 0, sh = 0;
        for (int r = 0; r < rules.nrules; ++r) { if (rules.r[r].mode == MGR_ACTIVE) act++; else if (rules.r[r].mode == MGR_SHADOW) sh++; }
        jb(&j, ",\"rules\":{\"version\":%u,\"active\":%d,\"shadow\":%d}", rules.version, act, sh);
    }
    jb(&j, ",\"procs\":[");
    int first = 1, listed = 0;
    /* Managed processes first, so that if the record is full only unmanaged ones are left out. */
    for (int pass = 0; pass < 2; ++pass) {
        for (int i = 0; i < nprocs; ++i) {
            mg_proc *p = &procs[i];
            int managed = !p->protected_ && p->cls != MG_UNMANAGED;
            if (managed != (pass == 0)) continue;
            size_t mark = j.len;
            jb(&j, "%s{\"pid\":%d,\"name\":", first ? "" : ",", p->pid);
            jb_str(&j, p->name);
            jb(&j, ",\"start_ns\":%llu", (unsigned long long)qs[i].start_ns);   /* cached: read at discovery and on exec */
            jb(&j, ",\"class\":\"%s\",\"private\":%llu,\"cap\":%llu,\"cap_reason\":\"%s\",\"tier\":%u,\"leak\":%d,\"protected\":%d",
               mg_class_names[p->cls], (unsigned long long)p->priv, (unsigned long long)p->cap, mg_cap_reason_names[p->cap ? p->cap_reason : 0],
               p->tier_set ? p->tier_applied : 0, p->leak, p->protected_);
            if (qs[i].granted || qs[i].reclaimable) jb(&j, ",\"granted\":%llu,\"reclaimable\":%llu", (unsigned long long)qs[i].granted, (unsigned long long)qs[i].reclaimable);
            jb(&j, "}");
            if (j.overflow || j.len > j.cap - 96) { j.len = mark; j.overflow = 0; buf[j.len] = 0; pass = 2; break; }
            first = 0;
            listed++;
        }
    }
    jb(&j, "],\"procs_listed\":%d", listed);
    record_end(&j, "sample");
}

/* Re-reads a process's program name; after an exec it is classified again from the rules. */
static void recheck_name(int i) {
    char name[MG_NAME];
    if (read_name(procs[i].pid, name, sizeof name) != 0 || strcmp(name, procs[i].name) == 0) return;
    char old[MG_NAME];
    snprintf(old, sizeof old, "%s", procs[i].name);
    snprintf(procs[i].name, MG_NAME, "%s", name);
    if (procs[i].src != MG_SRC_REMOTE) mg_classify(&cfg, &procs[i]);
    if (procs[i].pid == getpid()) { procs[i].protected_ = 1; procs[i].cls = MG_UNMANAGED; }
    disarm_grow(i);
    /* identity cache: an exec is the one moment the start time changes, so re-read it only here */
    uint64_t t = mg_read_start_ns(procs[i].pid);
    if (t) qs[i].start_ns = t;
    qs[i].rx.named_ns = now_ns();
    qs[i].rx.mask = mgr_mask_for(&rules, name);
    if (qs[i].lim_applied[0] || qs[i].lim_applied[1]) { refresh_identity(i); save_state(); }   /* limits survive exec: journal who has them now */
    char extra[128];
    jbuf ej = { extra, sizeof extra, 0, 0 };
    jb(&ej, "\"old_name\":");
    jb_str(&ej, old);
    emit_proc_event("process_exec", &procs[i], procs[i].pid, extra);
}

static void grant_tick(uint64_t now);
static void run_learned_rules(uint64_t now);

static void on_tick_work(uint64_t now) {
    if (mg_lease_expired(&lease, now)) {
        char why[96];
        snprintf(why, sizeof why, "lease expired: no renewal from %s for %llu ms", lease.holder,
                 (unsigned long long)((now - lease.renewed_ns) / MG_MS));
        lease.active = 0;
        lease_fallback(now, "lease_expired", why);
    }
    long long f = value_now(free_id);
    if (f >= 0) st.free = (uint64_t)f;
    for (int i = 0; i < nprocs; ++i) {
        long long v = value_now(qs[i].read_id);
        if (v >= 0) mg_hist_push(&procs[i], now, (uint64_t)v);
        /* A shell can exec a workload long after its creation (delayed OTA jobs).
         * QNX sends a create event for the shell but keeps the PID across exec. */
        if (qs[i].name_checks > 0 || !strcmp(procs[i].name, "sh") || !strcmp(procs[i].name, "ksh")) {
            if (qs[i].name_checks > 0) qs[i].name_checks--;
            recheck_name(i);
        }
    }
    grant_tick(now);
    run_rules(now, "tick", now);        /* reflexes first: the configured rules and pressure levels */
    run_learned_rules(now);             /* then the learned (anticipation) rules, bounded */
    emit_sample(now);
}

/* ---------- pulse handlers ---------- */

/* Fresh private-memory values for the managed processes, so that a decision taken between two
 * ticks (on a kernel trigger) freezes at what the process holds now, not 500 ms ago. */
static void refresh_managed(uint64_t now) {
    for (int i = 0; i < nprocs; ++i) {
        if (procs[i].protected_ || procs[i].cls == MG_UNMANAGED) continue;
        long long v = value_now(qs[i].read_id);
        if (v >= 0) mg_hist_push(&procs[i], now, (uint64_t)v);
    }
}

static void safe_copy(char *dst, size_t n, const char *src);

/* ---------- admission and verified reclaim ----------
 *
 * A process asks before a large allocation (DCMD_MEMGOV_REQUEST). If free RAM above the reserve,
 * minus what earlier grants promised and is not used yet, covers it, memgov grants at once.
 * Otherwise it asks cooperative processes that declared idle, reclaimable memory to release some
 * (MEMGOV_EVENT_RECLAIM), holds the reply, and on each acknowledgement reads the donor's private
 * memory: only the drop is credited. When every donor answered (or at the timeout) it grants what
 * the headroom allows now, if that is at least the requester's useful minimum. A grant raises a
 * budgeted process's ceiling for hold_ms. Requests, releases and grants are bounded in number. */

#define MAX_GRANTS  16
#define MAX_DONORS  4
#define MAX_WAITING 4

typedef struct {
    int pid;
    uint64_t asked, before, acked, observed, credited, t_ack;
    int done, refused, timed_out;
} donor_t;

typedef struct {
    int used, waiting, committed;
    uint32_t id;
    int pid;
    rcvid_t rcvid;                  /* held reply while waiting, 0 if none */
    uint64_t want, min, t_req, deadline, hold_ns, expires;
    uint64_t granted, base_priv, credited;
    int64_t headroom_at_request;
    int ndonors;
    donor_t d[MAX_DONORS];
    /* Proactive reclaim (a learned rule or the supervisor anticipates demand): donors are asked the
     * same way, nobody is granted anything, the verified credit is only recorded. */
    int proactive;
    int rule;                       /* index in the ruleset, -1 for a supervisor command */
    char source[24];
} grant_t;

static grant_t grants[MAX_GRANTS];
static uint32_t next_grant_id = 1;
static uint64_t grants_given, grants_denied, reclaim_asked_bytes, reclaim_credited_bytes;

static grant_t *grant_of(int pid) {
    for (int k = 0; k < MAX_GRANTS; ++k) if (grants[k].used && grants[k].pid == pid) return &grants[k];
    return NULL;
}

static uint64_t grant_reserve(void) { return st.total * cfg.grant_reserve_pct / 100; }

/* Promised and not in use yet: a grant counts until the process has allocated it. */
static uint64_t grants_outstanding(void) {
    uint64_t sum = 0;
    for (int k = 0; k < MAX_GRANTS; ++k) {
        grant_t *g = &grants[k];
        if (!g->used || !g->committed) continue;
        int i = find_proc(g->pid);
        uint64_t priv = i >= 0 ? procs[i].priv : 0, promised = g->base_priv + g->granted;
        if (promised > priv) sum += promised - priv;
    }
    return sum;
}

static int64_t grant_headroom(uint64_t now) {
    long long f = value_now(free_id);
    if (f >= 0) st.free = (uint64_t)f;
    refresh_managed(now);
    return mg_headroom(st.free, grant_reserve(), grants_outstanding());
}

static struct mg_ocb *subscriber_of(int pid) {
    for (int k = 0; k < MAX_OCBS; ++k)
        if (ocbs[k] && ocbs[k]->subscribed && ocbs[k]->sub_pid == pid) return ocbs[k];
    return NULL;
}

static void grant_event(const char *kind, const grant_t *g, const char *fmt, ...) {
    char extra[512];
    int n = snprintf(extra, sizeof extra, "\"id\":%u", g->id);
    if (fmt && n > 0 && (size_t)n < sizeof extra) {
        extra[n++] = ',';
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(extra + n, sizeof extra - (size_t)n, fmt, ap);
        va_end(ap);
    }
    int i = find_proc(g->pid);
    emit_proc_event(kind, i >= 0 ? &procs[i] : NULL, g->pid, extra);
}

static void fill_grant(memgov_grant_t *r, const grant_t *g, int result, const char *msg, uint64_t now) {
    memset(r, 0, sizeof *r);
    r->result = result;
    r->id = g->id;
    r->granted_bytes = result ? 0 : g->granted;
    int i = find_proc(g->pid);
    r->limit_bytes = i >= 0 ? procs[i].cap : 0;
    r->reclaimed_bytes = g->credited;
    r->wait_ms = (uint32_t)((now - g->t_req) / MG_MS);
    r->donors = (uint32_t)g->ndonors;
    safe_copy(r->message, sizeof r->message, msg);
}

/* Donors that did not answer: their pending request is withdrawn (a late answer is stale). */
static void withdraw_donors(grant_t *g, int timed_out) {
    for (int k = 0; k < g->ndonors; ++k) {
        donor_t *d = &g->d[k];
        int j = find_proc(d->pid);
        if (j >= 0 && qs[j].rc_id == g->id) { qs[j].rc_id = 0; qs[j].rc_bytes = 0; }
        if (!d->done && timed_out) {
            d->timed_out = 1;
            d->done = 1;
            char extra[160];
            snprintf(extra, sizeof extra, "\"id\":%u,\"asked\":%llu", g->id, (unsigned long long)d->asked);
            emit_proc_event("reclaim_timeout", j >= 0 ? &procs[j] : NULL, d->pid, extra);
        }
    }
}

/* Grants what fits now (at least the minimum) or refuses. Returns 0 or an errno; msg says why. */
static int grant_decide(grant_t *g, uint64_t now, char *msg, size_t msgn) {
    int64_t h = grant_headroom(now);
    uint64_t size = mg_grant_size(h, g->want, g->min);
    int i = find_proc(g->pid);
    if (!size || i < 0) {
        snprintf(msg, msgn, "not enough RAM: headroom %lld KiB, wanted %llu KiB (at least %llu)", (long long)(h / 1024),
                 (unsigned long long)(g->want / 1024), (unsigned long long)(g->min / 1024));
        grants_denied++;
        grant_event("grant_denied", g, "\"want\":%llu,\"min\":%llu,\"headroom\":%lld,\"credited\":%llu,\"donors\":%d,\"wait_ms\":%llu",
                    (unsigned long long)g->want, (unsigned long long)g->min, (long long)h, (unsigned long long)g->credited, g->ndonors,
                    (unsigned long long)((now - g->t_req) / MG_MS));
        return EAGAIN;
    }
    g->granted = size;
    qs[i].granted = size;
    g->committed = 1;
    g->waiting = 0;
    g->base_priv = procs[i].priv;
    g->expires = now + g->hold_ns;
    if (procs[i].budget) {
        uint64_t need = procs[i].priv + size;
        procs[i].grant = need > procs[i].budget ? need - procs[i].budget : 0;
    }
    grants_given++;
    run_rules(now, "grant", now);
    i = find_proc(g->pid);
    snprintf(msg, msgn, "%s %llu KiB%s", size < g->want ? "granted part:" : "granted", (unsigned long long)(size / 1024),
             g->credited ? " (after verified release by other processes)" : "");
    grant_event("grant", g, "\"want\":%llu,\"min\":%llu,\"granted\":%llu,\"credited\":%llu,\"headroom\":%lld,\"donors\":%d,\"wait_ms\":%llu,"
                "\"limit\":%llu,\"hold_ms\":%llu",
                (unsigned long long)g->want, (unsigned long long)g->min, (unsigned long long)size, (unsigned long long)g->credited, (long long)h,
                g->ndonors, (unsigned long long)((now - g->t_req) / MG_MS), (unsigned long long)(i >= 0 ? procs[i].cap : 0),
                (unsigned long long)(g->hold_ns / MG_MS));
    return 0;
}

static void proactive_done(grant_t *g, uint64_t now);

/* Answers a request whose reply memgov held while donors released memory. */
static void grant_finish_held(grant_t *g, uint64_t now) {
    char msg[96];
    withdraw_donors(g, 1);
    if (g->proactive) { proactive_done(g, now); return; }
    int result = grant_decide(g, now, msg, sizeof msg);
    if (g->rcvid) {
        struct { struct _io_devctl_reply o; memgov_grant_t r; } reply;
        memset(&reply, 0, sizeof reply);
        fill_grant(&reply.r, g, result, msg, now);
        reply.o.nbytes = sizeof reply.r;
        MsgReply(g->rcvid, EOK, &reply, sizeof reply);
        g->rcvid = 0;
    }
    g->waiting = 0;
    if (result) memset(g, 0, sizeof *g);
}

static void grant_end(grant_t *g, const char *why, uint64_t now) {
    int i = find_proc(g->pid);
    withdraw_donors(g, 0);
    if (g->committed) {
        grant_event("grant_end", g, "\"granted\":%llu,\"held_ms\":%llu,\"reason\":\"%s\"", (unsigned long long)g->granted,
                    (unsigned long long)((now - (g->expires - g->hold_ns)) / MG_MS), why);
        if (i >= 0) { procs[i].grant = 0; qs[i].granted = 0; }
    }
    memset(g, 0, sizeof *g);
    if (i >= 0) run_rules(now, "grant_end", now);
}

/* Asks the best donors for `need` bytes: background before normal, most reclaimable first. Never
 * the requester, a critical or protected process, one that is waiting for a grant itself, or one
 * already asked. Returns how many were asked. */
static int grant_ask_donors(grant_t *g, int requester, uint64_t need, uint64_t now, uint64_t rule_bit, const char *glob) {
    while (need && g->ndonors < MAX_DONORS) {
        int best = -1;
        for (int j = 0; j < nprocs; ++j) {
            mg_proc *p = &procs[j];
            if (j == requester || p->protected_ || p->terminated || (p->cls != MG_NORMAL && p->cls != MG_BACKGROUND)) continue;
            if (rule_bit && !(qs[j].rx.mask & rule_bit)) continue;      /* proactive: only the donors the rule names */
            if (glob && !mg_glob(glob, p->name)) continue;
            if (!qs[j].reclaimable || qs[j].rc_id || !subscriber_of(p->pid)) continue;
            grant_t *other = grant_of(p->pid);
            if (other && other->waiting) continue;
            if (best < 0 || p->cls > procs[best].cls || (p->cls == procs[best].cls && qs[j].reclaimable > qs[best].reclaimable)) best = j;
        }
        if (best < 0) break;
        struct mg_ocb *o = subscriber_of(procs[best].pid);
        uint64_t ask = qs[best].reclaimable < need ? qs[best].reclaimable : need;
        donor_t *d = &g->d[g->ndonors++];
        memset(d, 0, sizeof *d);
        d->pid = procs[best].pid;
        d->asked = ask;
        d->before = procs[best].priv;
        qs[best].rc_id = g->id;
        qs[best].rc_bytes = ask;
        qs[best].rc_deadline = g->deadline;
        struct sigevent ev = o->sub_ev;
        if (ev.sigev_notify & SIGEV_FLAG_UPDATEABLE) ev.sigev_value.sival_int = MEMGOV_EVENT_RECLAIM;
        int delivered = MsgDeliverEvent(o->sub_rcvid, &ev) == 0;
        reclaim_asked_bytes += ask;
        char extra[192];
        snprintf(extra, sizeof extra, "\"id\":%u,\"for_pid\":%d,\"asked\":%llu,\"reclaimable\":%llu,\"deadline_ms\":%llu,\"delivered\":%s", g->id, g->pid,
                 (unsigned long long)ask, (unsigned long long)qs[best].reclaimable, (unsigned long long)((g->deadline - now) / MG_MS),
                 delivered ? "true" : "false");
        emit_proc_event("reclaim_request", &procs[best], procs[best].pid, extra);
        need -= ask;
    }
    return g->ndonors;
}

static void grant_ack(int pid, const memgov_ack_t *a, uint64_t now) {
    int i = find_proc(pid);
    grant_t *g = NULL;
    donor_t *d = NULL;
    for (int k = 0; k < MAX_GRANTS && !d; ++k) {
        if (!grants[k].used || !grants[k].waiting || grants[k].id != a->id) continue;
        /* The periodic tick may not have run yet. The deadline applies to ACKs
         * too, otherwise event ordering could credit an already expired request. */
        if (now >= grants[k].deadline) {
            grant_finish_held(&grants[k], now);
            break;
        }
        for (int m = 0; m < grants[k].ndonors; ++m)
            if (grants[k].d[m].pid == pid && !grants[k].d[m].done) { g = &grants[k]; d = &grants[k].d[m]; break; }
    }
    if (!d || i < 0) {
        char extra[160];
        snprintf(extra, sizeof extra, "\"id\":%u,\"released\":%llu,\"stale\":true", a->id, (unsigned long long)a->released_bytes);
        emit_proc_event("reclaim_ack", i >= 0 ? &procs[i] : NULL, pid, extra);
        if (i >= 0 && qs[i].rc_id == a->id) qs[i].rc_id = 0;
        return;
    }
    long long v = value_now(qs[i].read_id);
    /* A cached sample is not evidence of release for this acknowledgement. */
    uint64_t after = v >= 0 ? (uint64_t)v : d->before;
    if (v >= 0) mg_hist_push(&procs[i], now, after);
    d->acked = a->refused ? 0 : a->released_bytes;
    d->observed = d->before > after ? d->before - after : 0;
    d->credited = mg_credit(d->acked, d->before, after);
    d->refused = a->refused != 0;
    d->done = 1;
    d->t_ack = now;
    g->credited += d->credited;
    reclaim_credited_bytes += d->credited;
    qs[i].rc_id = 0;
    qs[i].rc_bytes = 0;
    qs[i].reclaimable = qs[i].reclaimable > d->credited ? qs[i].reclaimable - d->credited : 0;
    char extra[320];
    snprintf(extra, sizeof extra, "\"id\":%u,\"for_pid\":%d,\"asked\":%llu,\"acked\":%llu,\"observed\":%llu,\"credited\":%llu,\"refused\":%s,\"measurement_valid\":%s,\"ms\":%.3f",
             g->id, g->pid, (unsigned long long)d->asked, (unsigned long long)d->acked, (unsigned long long)d->observed,
             (unsigned long long)d->credited, d->refused ? "true" : "false", v >= 0 ? "true" : "false", (double)(now - g->t_req) / 1e6);
    emit_proc_event("reclaim_ack", &procs[i], pid, extra);
    for (int m = 0; m < g->ndonors; ++m) if (!g->d[m].done) return;
    grant_finish_held(g, now);
}

/* Timeouts of held requests, expiry of grants, and processes that went away. */
static void grant_tick(uint64_t now) {
    for (int k = 0; k < MAX_GRANTS; ++k) {
        grant_t *g = &grants[k];
        if (!g->used) continue;
        if (!g->proactive && find_proc(g->pid) < 0) { g->rcvid = 0; grant_end(g, "process exited", now); continue; }
        if (g->waiting && now >= g->deadline) grant_finish_held(g, now);
        else if (g->committed && now >= g->expires) grant_end(g, "expired", now);
    }
}

/* A process died: its own grant ends; as a donor it counts as answered (its memory is free now,
 * which the headroom sees, but nothing is credited to it). */
static void grant_process_died(int pid, uint64_t now) {
    for (int k = 0; k < MAX_GRANTS; ++k) {
        grant_t *g = &grants[k];
        if (!g->used) continue;
        if (g->pid == pid) { g->rcvid = 0; grant_end(g, "process exited", now); continue; }
        if (!g->waiting) continue;
        int pending = 0;
        for (int m = 0; m < g->ndonors; ++m) {
            if (g->d[m].pid == pid && !g->d[m].done) g->d[m].done = 1;
            if (!g->d[m].done) pending++;
        }
        if (!pending) grant_finish_held(g, now);
    }
}

/* DCMD_MEMGOV_REQUEST. Returns 1 if the reply is held (memgov answers later). */
static int grant_request(resmgr_context_t *ctp, memgov_request_msg_t *m, uint64_t now) {
    memgov_request_t req = m->in;
    memgov_grant_t *res = &m->out;
    int pid = ctp->info.pid;
    int i = find_proc(pid);
    if (i < 0) i = add_proc(pid, now, "process_found");
    grant_t tmp;
    memset(&tmp, 0, sizeof tmp);
    tmp.pid = pid;
    tmp.t_req = now;
    if (i < 0) { fill_grant(res, &tmp, ESRCH, "process not tracked", now); return 0; }
    recheck_name(i);
    i = find_proc(pid);
    grant_t *old = grant_of(pid);
    if (old && old->waiting) { fill_grant(res, &tmp, EBUSY, "a request of this process is already waiting", now); return 0; }
    if (!req.bytes) {
        if (old) { tmp = *old; grant_end(old, "given back", now); }
        fill_grant(res, &tmp, 0, old ? "grant given back" : "no grant held", now);
        res->granted_bytes = 0;
        return 0;
    }
    mg_proc *p = &procs[i];
    const char *bad = NULL;
    if (p->protected_ || p->cls == MG_UNMANAGED) bad = "only managed processes take part";
    else if (req.timeout_ms < 10 || req.timeout_ms > 10000) bad = "timeout_ms must be 10..10000";
    else if (req.hold_ms > 600000) bad = "hold_ms must be at most 600000";
    else if (req.min_bytes > req.bytes) bad = "min_bytes is larger than bytes";
    else if (req.bytes > st.total * cfg.grant_max_pct / 100) bad = "more than grant.max_pct of RAM";
    if (bad) { fill_grant(res, &tmp, p->protected_ || p->cls == MG_UNMANAGED ? EPERM : EINVAL, bad, now); return 0; }
    if (dry_run) {
        tmp.granted = req.bytes;
        fill_grant(res, &tmp, 0, "dry-run: nothing is enforced", now);
        return 0;
    }
    int waiting = 0;
    grant_t *g = NULL;
    for (int k = 0; k < MAX_GRANTS; ++k) {
        if (grants[k].used && grants[k].waiting) waiting++;
        if (!grants[k].used && !g) g = &grants[k];
    }
    if (old) { grant_end(old, "replaced by a new request", now); g = old; }
    if (!g || waiting >= MAX_WAITING) { fill_grant(res, &tmp, EAGAIN, "too many requests at once", now); return 0; }
    memset(g, 0, sizeof *g);
    g->used = 1;
    g->id = next_grant_id++;
    g->pid = pid;
    g->want = req.bytes;
    g->min = req.min_bytes;
    g->t_req = now;
    g->deadline = now + (uint64_t)req.timeout_ms * MG_MS;
    g->hold_ns = (uint64_t)(req.hold_ms ? req.hold_ms : 60000) * MG_MS;
    int64_t h = grant_headroom(now);
    g->headroom_at_request = h;
    char msg[96];
    if (h < (int64_t)g->want) {
        uint64_t need = g->want - (uint64_t)(h > 0 ? h : 0);
        if (grant_ask_donors(g, find_proc(pid), need, now, 0, NULL)) {
            g->waiting = 1;
            g->rcvid = ctp->rcvid;
            grant_event("grant_request", g, "\"want\":%llu,\"min\":%llu,\"headroom\":%lld,\"need\":%llu,\"donors\":%d,\"timeout_ms\":%u",
                        (unsigned long long)g->want, (unsigned long long)g->min, (long long)h, (unsigned long long)need, g->ndonors, req.timeout_ms);
            return 1;
        }
    }
    grant_event("grant_request", g, "\"want\":%llu,\"min\":%llu,\"headroom\":%lld,\"need\":0,\"donors\":0,\"timeout_ms\":%u",
                (unsigned long long)g->want, (unsigned long long)g->min, (long long)h, req.timeout_ms);
    int result = grant_decide(g, now, msg, sizeof msg);
    fill_grant(res, g, result, msg, now);
    if (result) memset(g, 0, sizeof *g);
    return 0;
}

/* ---------- learned rules and proactive reclaim ----------
 *
 * Learned rules (memgov_rules.h) anticipate: they act on precursors (a known process just started,
 * a known growth pattern) before free RAM falls, using only actions memgov already has. They run
 * after the reflexes on every tick, never instead of them. Cost: O(rules x conditions x processes)
 * bit tests; the patterns are matched once per process name. */

static void emit_rule_event(const char *kind, const mgr_rule *r, const char *fmt, ...) {
    char extra[512];
    int n = snprintf(extra, sizeof extra, "\"rule\":\"%s\",\"version\":%u,\"origin\":\"%s\",\"mode\":\"%s\",\"hash\":%u", r->id, r->version,
                     mgr_origin_names[r->origin], mgr_mode_names[r->mode], r->hash);
    if (fmt && n > 0 && (size_t)n < sizeof extra) {
        extra[n++] = ',';
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(extra + n, sizeof extra - (size_t)n, fmt, ap);
        va_end(ap);
    }
    emit_proc_event(kind, NULL, 0, extra);
}

/* Asks cooperative donors (only those the rule or command names) to release `bytes` now. Returns the
 * number of donors asked (0: nobody eligible; nothing is pending then). */
static int proactive_reclaim(uint64_t bytes, uint64_t rule_bit, const char *glob, int rule, const char *source, uint64_t now) {
    int waiting = 0;
    grant_t *g = NULL;
    for (int k = 0; k < MAX_GRANTS; ++k) {
        if (grants[k].used && grants[k].waiting) waiting++;
        if (grants[k].used && grants[k].proactive && grants[k].rule == rule && rule >= 0) return 0;   /* one at a time per rule */
        if (!grants[k].used && !g) g = &grants[k];
    }
    if (!g || waiting >= MAX_WAITING) return 0;
    memset(g, 0, sizeof *g);
    g->used = 1;
    g->proactive = 1;
    g->rule = rule;
    safe_copy(g->source, sizeof g->source, source);
    g->id = next_grant_id++;
    g->pid = 0;
    g->want = bytes;
    g->t_req = now;
    g->deadline = now + 2000 * MG_MS;
    int asked = grant_ask_donors(g, -1, bytes, now, rule_bit, glob);
    if (!asked) { memset(g, 0, sizeof *g); return 0; }
    g->waiting = 1;
    return asked;
}

static void proactive_done(grant_t *g, uint64_t now) {
    uint64_t asked = 0;
    int refused = 0, timed_out = 0;
    for (int m = 0; m < g->ndonors; ++m) { asked += g->d[m].asked; refused += g->d[m].refused; timed_out += g->d[m].timed_out; }
    char extra[384];
    snprintf(extra, sizeof extra, "\"id\":%u,\"source\":\"%s\",\"want\":%llu,\"asked\":%llu,\"credited\":%llu,\"donors\":%d,\"refused\":%d,\"timed_out\":%d,\"ms\":%llu",
             g->id, g->source, (unsigned long long)g->want, (unsigned long long)asked, (unsigned long long)g->credited, g->ndonors, refused, timed_out,
             (unsigned long long)((now - g->t_req) / MG_MS));
    emit_proc_event("proactive_reclaim", NULL, 0, extra);
    if (g->rule >= 0 && g->rule < rules.nrules) {
        char why[96];
        mgr_rule *r = &rules.r[g->rule];
        if (mgr_note_credit(r, g->credited, why, sizeof why)) emit_rule_event("rule_demoted", r, "\"reason\":\"%s\"", why);
    }
    memset(g, 0, sizeof *g);
}

static void run_learned_rules(uint64_t now) {
    if (!rules.nrules) return;
    static mgr_procx x[MAX_PROCS];
    for (int i = 0; i < nprocs; ++i) x[i] = qs[i].rx;
    mgr_fire fire[MGR_MAX_RULES];
    int n = mgr_eval(&rules, &st, procs, x, nprocs, now, fire, MGR_MAX_RULES);
    for (int k = 0; k < n; ++k) {
        mgr_rule *r = &rules.r[fire[k].rule];
        const mgr_act *a = &r->act;
        uint64_t bit = a->kind == MGR_A_NOTE ? 0 : 1ull << a->glob;
        /* who the action would touch: valid targets only (never critical, protected, unmanaged) */
        char targets[256];
        jbuf tj = { targets, sizeof targets, 0, 0 };
        uint64_t target_priv = 0, reclaimable = 0;
        int ntargets = 0;
        jb(&tj, "[");
        for (int i = 0; i < nprocs && bit; ++i) {
            if (!(qs[i].rx.mask & bit) || !mgr_target_ok(&procs[i])) continue;
            jb(&tj, "%s%d", ntargets ? "," : "", procs[i].pid);
            ntargets++;
            target_priv += procs[i].priv;
            reclaimable += qs[i].reclaimable;
        }
        jb(&tj, "]");
        if (tj.overflow) snprintf(targets, sizeof targets, "[]");
        int asked = 0, frozen = 0;
        if (!fire[k].shadow && !dry_run) {
            char trig[40];
            snprintf(trig, sizeof trig, "rule:%s", r->id);
            if (a->kind == MGR_A_RECLAIM) {
                uint64_t want = (uint64_t)a->mib * MG_MIB, most = st.total * cfg.grant_max_pct / 100;
                asked = proactive_reclaim(want < most ? want : most, bit, NULL, fire[k].rule, trig, now);
            } else if (a->kind == MGR_A_FREEZE) {
                for (int i = 0; i < nprocs; ++i) {
                    mg_proc *p = &procs[i];
                    if (!(qs[i].rx.mask & bit) || !mgr_target_ok(p)) continue;
                    uint64_t v = mg_freeze_value(&cfg, p);
                    if (p->cap && p->cap <= v) continue;
                    mg_action act = { .kind = MG_ACT_CAP, .pid = p->pid, .old_value = p->cap, .new_value = v };
                    snprintf(act.reason, MG_REASON, "learned rule %s v%u: frozen at current usage before pressure", r->id, r->version);
                    p->cap = v; p->cap_reason = MG_CAP_PRESSURE; p->cap_ns = now;
                    if (p->freezes < 30) p->freezes++;
                    apply_action(&act, "rule", trig, now, NULL);
                    frozen++;
                }
            }
        }
        emit_rule_event(fire[k].shadow ? "rule_would_fire" : "rule_fired", r,
                        "\"action\":\"%s\",\"target\":\"%s\",\"mib\":%u,\"targets\":%s,\"targets_private\":%llu,\"targets_reclaimable\":%llu,"
                        "\"free\":%llu,\"level\":\"%s\",\"donors_asked\":%d,\"frozen\":%d,\"dry_run\":%s",
                        mgr_act_names[a->kind], a->kind == MGR_A_NOTE ? "" : rules.globs[a->glob], a->mib, targets,
                        (unsigned long long)target_priv, (unsigned long long)reclaimable, (unsigned long long)st.free, mg_level_names[st.level], asked,
                        frozen, dry_run ? "true" : "false");
        char why[96];
        if (!fire[k].shadow && mgr_note_fire(r, now, why, sizeof why)) emit_rule_event("rule_demoted", r, "\"reason\":\"%s\"", why);
    }
}

/* Installs a parsed set: counters carried over, every process's pattern mask recomputed. memgov is
 * single-threaded, so the replacement is atomic with respect to evaluation. */
static void rules_install(const mgr_set *next, const char *source, uint64_t now) {
    static mgr_set tmp;
    tmp = *next;
    mgr_adopt_counters(&tmp, &rules);
    rules = tmp;
    for (int i = 0; i < nprocs; ++i) qs[i].rx.mask = mgr_mask_for(&rules, procs[i].name);
    int act = 0, sh = 0, dis = 0;
    for (int r = 0; r < rules.nrules; ++r) { if (rules.r[r].mode == MGR_ACTIVE) act++; else if (rules.r[r].mode == MGR_SHADOW) sh++; else dis++; }
    char extra[192];
    snprintf(extra, sizeof extra, "\"source\":\"%s\",\"set_version\":%u,\"rules\":%d,\"active\":%d,\"shadow\":%d,\"disabled\":%d", source, rules.version,
             rules.nrules, act, sh, dis);
    emit_proc_event("ruleset_loaded", NULL, 0, extra);
    (void)now;
}

/* The target's own validated ruleset (written by memgov-agent, CRC-checked). Rules in it are trusted as
 * promoted: they keep working with no controller and no network. A damaged file loads nothing. */
static void load_ruleset_file(uint64_t now) {
    if (!ruleset_path) return;
    static char text[MGR_TEXT_MAX + 2];
    FILE *f = fopen(ruleset_path, "r");
    if (!f) {
        char extra[256];
        jbuf ej = { extra, sizeof extra, 0, 0 };
        jb(&ej, "\"source\":\"file\",\"error\":\"%s\",\"path\":", strerror(errno));
        jb_str(&ej, ruleset_path);
        emit_proc_event("ruleset_missing", NULL, 0, ej.overflow ? NULL : extra);
        return;
    }
    size_t len = fread(text, 1, MGR_TEXT_MAX + 1, f);
    fclose(f);
    text[len] = 0;
    static mgr_set next;
    char err[160];
    if (len > MGR_TEXT_MAX || !mgr_parse_set(&next, text, 1, err, sizeof err)) {
        char extra[320];
        jbuf ej = { extra, sizeof extra, 0, 0 };
        jb(&ej, "\"source\":\"file\",\"error\":");
        jb_str(&ej, len > MGR_TEXT_MAX ? "file too large" : err);
        emit_proc_event("ruleset_rejected", NULL, 0, ej.overflow ? NULL : extra);
        return;
    }
    rules_install(&next, "file", now);
}

static int on_pulse(message_context_t *ctp, int code, unsigned flags, void *handle) {
    (void)flags; (void)handle;
    uint64_t now = now_ns();
    int value = ctp->msg->pulse.value.sival_int;
    switch (code) {
    case CODE_TICK:
        on_tick_work(now);
        break;
    case CODE_FREE: {
        long long f = value_now(free_id);
        if (f >= 0) st.free = (uint64_t)f;
        refresh_managed(now);
        run_rules(now, "free_trigger", now);
        break;
    }
    case CODE_CREATE:
        if (add_proc(value, now, "process_create") >= 0) run_rules(now, "process_create", now);
        break;
    case CODE_DEATH: {
        int i = find_proc(value);
        if (i >= 0) {
            char extra[64];
            snprintf(extra, sizeof extra, "\"terminated_by_memgov\":%d", procs[i].terminated);
            emit_proc_event("process_death", &procs[i], value, extra);
            remove_proc(i);
            grant_process_died(value, now);
        }
        break;
    }
    case CODE_GROW: {
        int i = find_proc(value);
        if (i < 0) break;
        long long f = value_now(free_id);
        if (f >= 0) st.free = (uint64_t)f;
        refresh_managed(now);
        arm_grow(i);
        run_rules(now, "growth_trigger", now);
        break;
    }
    case CODE_CONTIG: {
        contig_failures++;
        char extra[64];
        snprintf(extra, sizeof extra, "\"count\":%llu", (unsigned long long)contig_failures);
        emit_proc_event("contig_alloc_fail", NULL, 0, extra);
        break;
    }
    }
    return 0;
}

/* ---------- resource manager ---------- */

static IOFUNC_OCB_T *ocb_calloc(resmgr_context_t *ctp, IOFUNC_ATTR_T *a) {
    (void)ctp; (void)a;
    struct mg_ocb *o = calloc(1, sizeof *o);
    if (!o) return NULL;
    for (int i = 0; i < MAX_OCBS; ++i) if (!ocbs[i]) { ocbs[i] = o; return o; }
    free(o);
    errno = EMFILE;
    return NULL;
}

static void ocb_free(IOFUNC_OCB_T *o) {
    for (int i = 0; i < MAX_OCBS; ++i) if (ocbs[i] == o) ocbs[i] = NULL;
    if (o->subscribed) {
        char extra[64];
        snprintf(extra, sizeof extra, "\"subscriber\":\"%s\"", o->sub_name);
        emit_proc_event("unsubscribe", NULL, o->sub_pid, extra);
    }
    free(o->status);
    free(o);
}

static iofunc_funcs_t ocb_funcs = { .nfuncs = _IOFUNC_NFUNCS, .ocb_calloc = ocb_calloc, .ocb_free = ocb_free };
static iofunc_mount_t mountpoint = { .funcs = &ocb_funcs };

static void build_status(struct mg_ocb *o) {
    size_t cap = 512 + (size_t)nprocs * 112;
    free(o->status);
    o->status = malloc(cap);
    o->status_len = 0;
    if (!o->status) return;
    jbuf j = { o->status, cap, 0, 0 };
    jb(&j, "memgov  level=%s  free=%.1f/%.1f MiB  tiers: normal=%u background=%u  %s\n", mg_level_names[st.level],
       st.free / (double)MG_MIB, st.total / (double)MG_MIB, cfg.tier[MG_NORMAL], cfg.tier[MG_BACKGROUND], dry_run ? "DRY-RUN" : "enforcing");
    jb(&j, "%-9s %-22s %-10s %12s %10s %5s %s\n", "PID", "NAME", "CLASS", "PRIVATE_MiB", "CAP_MiB", "TIER", "FLAGS");
    for (int i = 0; i < nprocs && !j.overflow; ++i) {
        mg_proc *p = &procs[i];
        char capbuf[16];
        if (p->cap) snprintf(capbuf, sizeof capbuf, "%.1f", p->cap / (double)MG_MIB); else snprintf(capbuf, sizeof capbuf, "-");
        jb(&j, "%-9d %-22.22s %-10s %12.1f %10s %5u %s%s%s\n", p->pid, p->name, p->protected_ ? "protected" : mg_class_names[p->cls],
           p->priv / (double)MG_MIB, capbuf, p->tier_set ? p->tier_applied : 0, p->leak ? "leak " : "", p->terminated ? "terminated " : "",
           p->src == MG_SRC_REMOTE ? "remote" : "");
    }
    o->status_len = j.len;
}

static int mg_read(resmgr_context_t *ctp, io_read_t *msg, RESMGR_OCB_T *o) {
    int status = iofunc_read_verify(ctp, msg, &o->hdr, NULL);
    if (status != EOK) return status;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) return ENOSYS;
    size_t nbytes = msg->i.nbytes;
    if (o->stream) {
        if (!stream_reply(o, ctp->rcvid, nbytes)) { o->pending = ctp->rcvid; o->pending_n = nbytes; }
        return _RESMGR_NOREPLY;
    }
    if (o->hdr.offset == 0 || !o->status) build_status(o);
    size_t off = (size_t)o->hdr.offset;
    size_t n = off < o->status_len ? o->status_len - off : 0;
    if (n > nbytes) n = nbytes;
    _IO_SET_READ_NBYTES(ctp, n);
    o->hdr.offset += n;
    if (!n) return _RESMGR_NPARTS(0);
    return _RESMGR_PTR(ctp, o->status + off, n);
}

static int caller_allowed(resmgr_context_t *ctp) {
    struct _client_info info;
    if (ConnectClientInfo(ctp->info.scoid, &info, 0) == -1) return 0;
    return info.cred.euid == 0 || (cfg.control_uid >= 0 && (int)info.cred.euid == cfg.control_uid);
}

static void safe_copy(char *dst, size_t n, const char *src) {
    size_t k = 0;
    while (k + 1 < n && src[k]) { dst[k] = src[k]; ++k; }
    dst[k] = 0;
}

static void fill_status(memgov_status_t *s) {
    memset(s, 0, sizeof *s);
    s->version = MEMGOV_API_VERSION;
    s->level = (uint32_t)st.level;
    s->t_ns = now_ns();
    s->total_bytes = st.total;
    s->free_bytes = st.free;
    s->seq = ring_next;
    s->tracked = (uint32_t)nprocs;
    for (int i = 0; i < MAX_OCBS; ++i) if (ocbs[i] && ocbs[i]->subscribed) s->subscribers++;
    for (int k = 0; k < MG_NCLASS; ++k) s->tier[k] = cfg.tier[k];
    s->dry_run = (uint32_t)dry_run;
    s->interval_ms = interval_ms;
    s->pid = (int32_t)getpid();
    s->lease_active = (uint32_t)lease.active;
    if (lease.active) {
        safe_copy(s->lease_holder, sizeof s->lease_holder, lease.holder);
        safe_copy(s->lease_mode, sizeof s->lease_mode, lease.mode);
        uint64_t now = now_ns();
        s->lease_ms_left = lease.expires_ns > now ? (uint32_t)((lease.expires_ns - now) / MG_MS) : 0;
    }
    s->fallbacks = fallbacks;
}

static void decision_reject(const char *source, const char *action, int pid, const char *why, int err) {
    char buf[768];
    jbuf j;
    record_begin(&j, buf, sizeof buf, "decision", now_ns());
    jb(&j, ",\"source\":\"%s\",\"trigger\":\"request\",\"action\":\"%s\",\"pid\":%d,\"reason\":", source, action, pid);
    jb_str(&j, why);
    jb(&j, ",\"applied\":false,\"dry_run\":%s,\"rejected\":%s,\"error\":", dry_run ? "true" : "false", err ? "true" : "false");
    jb_str(&j, errno_name(err));
    record_end(&j, "decision");
}

static int mg_devctl(resmgr_context_t *ctp, io_devctl_t *msg, RESMGR_OCB_T *o) {
    int status = iofunc_devctl_default(ctp, msg, &o->hdr);
    if (status != _RESMGR_DEFAULT) return status;
    void *data = _DEVCTL_DATA(msg->i);
    size_t in = msg->i.nbytes;
    size_t out = 0;
    uint64_t now = now_ns();
    switch ((unsigned)msg->i.dcmd) {
    case (unsigned)DCMD_MEMGOV_STATUS:
        fill_status((memgov_status_t *)data);
        out = sizeof(memgov_status_t);
        break;
    case (unsigned)DCMD_MEMGOV_SUBSCRIBE: {
        if (in < sizeof(memgov_subscribe_t)) return EINVAL;
        memgov_subscribe_t *s = data;
        o->subscribed = 1;
        o->sub_rcvid = ctp->rcvid;
        o->sub_ev = s->event;
        o->sub_pid = ctp->info.pid;
        safe_copy(o->sub_name, sizeof o->sub_name, s->name);
        int i = find_proc(o->sub_pid);
        if (!o->sub_name[0] && i >= 0) safe_copy(o->sub_name, sizeof o->sub_name, procs[i].name);
        char extra[96];
        jbuf ej = { extra, sizeof extra, 0, 0 };
        jb(&ej, "\"subscriber\":");
        jb_str(&ej, o->sub_name);
        emit_proc_event("subscribe", i >= 0 ? &procs[i] : NULL, o->sub_pid, extra);
        break;
    }
    case (unsigned)DCMD_MEMGOV_REPORT: {
        if (in < sizeof(memgov_report_t)) return EINVAL;
        memgov_report_t *r = data;
        char extra[512];
        jbuf ej = { extra, sizeof extra, 0, 0 };
        jb(&ej, "\"subscriber\":");
        jb_str(&ej, o->sub_name[0] ? o->sub_name : "?");
        jb(&ej, ",\"released\":%llu,\"items\":{", (unsigned long long)r->released_bytes);
        for (uint32_t k = 0; k < r->count && k < MEMGOV_REPORT_ITEMS; ++k) {
            char key[17];
            safe_copy(key, sizeof key, r->item[k].key);
            jb(&ej, "%s", k ? "," : "");
            jb_str(&ej, key);
            jb(&ej, ":%lld", (long long)r->item[k].value);
        }
        jb(&ej, "}");
        int i = find_proc(ctp->info.pid);
        if (i >= 0)
            for (uint32_t k = 0; k < r->count && k < MEMGOV_REPORT_ITEMS; ++k)
                if (strncmp(r->item[k].key, "reclaimable", sizeof r->item[k].key) == 0) qs[i].reclaimable = r->item[k].value > 0 ? (uint64_t)r->item[k].value : 0;
        emit_proc_event("report", i >= 0 ? &procs[i] : NULL, ctp->info.pid, ej.overflow ? NULL : extra);
        break;
    }
    case (unsigned)DCMD_MEMGOV_LIVE_PLAN: {
        if (in < sizeof(memgov_live_plan_t)) return EINVAL;
        memgov_live_plan_t req = ((memgov_live_plan_msg_t *)data)->in;
        memgov_result_t *res = &((memgov_live_plan_msg_t *)data)->out;
        mg_config next_cfg = cfg;
        mg_state next_st = st;
        mg_proc next_proc[MEMGOV_LIVE_CAPS];
        mg_action actions[MEMGOV_LIVE_CAPS];
        int indexes[MEMGOV_LIVE_CAPS], has[MEMGOV_LIVE_CAPS];
        char why[160] = "live plan accepted; verify enforcement telemetry";
        int err = 0;
        long long free_now = value_now(free_id);
        if (!caller_allowed(ctp) || dry_run || !lease.active || lease.fenced || lease.expires_ns <= now || strcmp(lease.holder, "ai-live")) err = EPERM;
        else if (!req.governor_start_ns || req.governor_start_ns != mg_read_start_ns(getpid()) ||
                 req.sample_ns > now || now - req.sample_ns > 2000 * MG_MS) err = ESTALE;
        else if (req.count > MEMGOV_LIVE_CAPS || req.normal < cfg.tier_min[MG_NORMAL] || req.normal > cfg.tier_max[MG_NORMAL] ||
                 req.background < cfg.tier_min[MG_BACKGROUND] || req.background > cfg.tier_max[MG_BACKGROUND]) err = EINVAL;
        else if (req.expected_normal != cfg.tier[MG_NORMAL] || req.expected_background != cfg.tier[MG_BACKGROUND]) err = ESTALE;
        else if (free_now < 0 || (uint64_t)free_now < req.free_floor || st.level == MG_CRIT) {
            err = EBUSY;
            snprintf(why, sizeof why, "free=%lld floor=%llu level=%d", free_now, (unsigned long long)req.free_floor, st.level);
        }
        if (!err) err = mg_remote_set_tier(&next_cfg, &next_st, MG_NORMAL, req.normal, 0, now, why, sizeof why);
        if (!err) err = mg_remote_set_tier(&next_cfg, &next_st, MG_BACKGROUND, req.background, 0, now, why, sizeof why);
        for (uint32_t k = 0; !err && k < req.count; ++k) {
            int i = find_proc(req.caps[k].pid);
            indexes[k] = i;
            for (uint32_t j = 0; j < k; ++j) if (req.caps[j].pid == req.caps[k].pid) err = EINVAL;
            if (err) break;
            if (i < 0 || !req.caps[k].start_ns || mg_read_start_ns(req.caps[k].pid) != req.caps[k].start_ns) { err = ESTALE; break; }
            recheck_name(i);
            mg_proc *p = &procs[i];
            long long used = value_now(qs[i].read_id);
            if (p->protected_ || (p->cls != MG_NORMAL && p->cls != MG_BACKGROUND) || mg_budget(p) ||
                (p->cap && p->cap_reason != MG_CAP_REMOTE)) { err = EPERM; break; }
            if (p->cls != req.caps[k].cls || p->cap != req.caps[k].expected_cap) { err = ESTALE; break; }
            if (used < 0 || req.caps[k].cap > st.total || (req.caps[k].cap &&
                (req.caps[k].cap < cfg.cap_min || req.caps[k].cap < (uint64_t)used))) { err = EINVAL; break; }
            next_proc[k] = *p;
            err = mg_remote_set_proc(&next_cfg, &next_st, &next_proc[k], -1, (int64_t)req.caps[k].cap,
                                     0, now, &actions[k], &has[k], why, sizeof why);
        }
        memset(res, 0, sizeof *res);
        res->result = err;
        if (err) {
            snprintf(res->message, sizeof res->message, "live preflight rejected: %s (%s)", strerror(err), why);
            decision_reject("ai-live", "live_plan", 0, res->message, err);
        } else {
            cfg = next_cfg;
            st = next_st;
            for (uint32_t k = 0; k < req.count; ++k) {
                procs[indexes[k]] = next_proc[k];
                if (has[k]) apply_action(&actions[k], "ai-live", "live_plan", now, "validated batch");
            }
            run_rules(now, "live_plan", now);
            res->applied = 1;
            safe_copy(res->message, sizeof res->message, "accepted; confirm with samples and decisions");
            emit_sample(now_ns());
        }
        out = sizeof(memgov_result_t);
        break;
    }
    case (unsigned)DCMD_MEMGOV_SET_PROC: {
        if (in < sizeof(memgov_set_proc_t)) return EINVAL;
        memgov_set_proc_t req = ((memgov_set_proc_msg_t *)data)->in;
        memgov_result_t *res = &((memgov_set_proc_msg_t *)data)->out;
        char source[17], reason[121], msgtxt[160];
        safe_copy(source, sizeof source, req.source[0] ? req.source : "remote");
        safe_copy(reason, sizeof reason, req.reason);
        int err;
        mg_action cap_act;
        int has_cap = 0;
        int i = find_proc(req.pid);
        if (!caller_allowed(ctp)) { err = EPERM; snprintf(msgtxt, sizeof msgtxt, "caller may not change policies"); }
        else if (fenced_now(now)) { err = EBUSY; snprintf(msgtxt, sizeof msgtxt, "fenced: %s holds the control lease (epoch %llu)", lease.holder, (unsigned long long)lease.epoch); }
        else if (i < 0) { err = ESRCH; snprintf(msgtxt, sizeof msgtxt, "pid %d is not tracked", req.pid); }
        else err = mg_remote_set_proc(&cfg, &st, &procs[i], req.cls, req.cap_bytes, dry_run || req.dry_run, now, &cap_act, &has_cap, msgtxt, sizeof msgtxt);
        memset(res, 0, sizeof *res);
        res->result = err;
        safe_copy(res->message, sizeof res->message, msgtxt);
        char why[300];
        snprintf(why, sizeof why, "%s%s%s", msgtxt, reason[0] ? " | " : "", reason);
        if (err) decision_reject(source, "set_proc", req.pid, why, err);
        else if (dry_run || req.dry_run) decision_reject(source, "set_proc", req.pid, why, 0);
        else {
            if (has_cap) { apply_action(&cap_act, source, "request", now, why); res->applied = 1; }
            run_rules(now, "request", now);
            if (i >= 0) arm_grow(find_proc(req.pid));
        }
        out = sizeof(memgov_result_t);
        break;
    }
    case (unsigned)DCMD_MEMGOV_SET_TIER: {
        if (in < sizeof(memgov_set_tier_t)) return EINVAL;
        memgov_set_tier_t req = ((memgov_set_tier_msg_t *)data)->in;
        memgov_result_t *res = &((memgov_set_tier_msg_t *)data)->out;
        char source[17], reason[121], msgtxt[160];
        safe_copy(source, sizeof source, req.source[0] ? req.source : "remote");
        safe_copy(reason, sizeof reason, req.reason);
        int err;
        uint32_t old = (req.cls >= 0 && req.cls < MG_NCLASS) ? cfg.tier[req.cls] : 0;
        if (!caller_allowed(ctp)) { err = EPERM; snprintf(msgtxt, sizeof msgtxt, "caller may not change policies"); }
        else if (fenced_now(now)) { err = EBUSY; snprintf(msgtxt, sizeof msgtxt, "fenced: %s holds the control lease (epoch %llu)", lease.holder, (unsigned long long)lease.epoch); }
        else err = mg_remote_set_tier(&cfg, &st, req.cls, req.tier, dry_run || req.dry_run, now, msgtxt, sizeof msgtxt);
        memset(res, 0, sizeof *res);
        res->result = err;
        safe_copy(res->message, sizeof res->message, msgtxt);
        char why[300];
        snprintf(why, sizeof why, "%s%s%s", msgtxt, reason[0] ? " | " : "", reason);
        if (err || dry_run || req.dry_run || old == cfg.tier[req.cls]) decision_reject(source, "set_tier", 0, why, err);
        else {
            char buf[768];
            jbuf j;
            record_begin(&j, buf, sizeof buf, "decision", now_ns());
            jb(&j, ",\"source\":\"%s\",\"trigger\":\"request\",\"action\":\"class_tier\",\"pid\":0,\"class\":\"%s\",\"old\":%u,\"new\":%u,\"reason\":",
               source, mg_class_names[req.cls], old, cfg.tier[req.cls]);
            jb_str(&j, why);
            jb(&j, ",\"applied\":true,\"dry_run\":false,\"error\":\"\",\"trigger_t_ns\":%llu,\"latency_ns\":0", (unsigned long long)now);
            record_end(&j, "decision");
            run_rules(now, "request", now);
            res->applied = 1;
        }
        out = sizeof(memgov_result_t);
        break;
    }
    case (unsigned)DCMD_MEMGOV_LEASE: {
        if (in < sizeof(memgov_lease_t)) return EINVAL;
        memgov_lease_t req = ((memgov_lease_msg_t *)data)->in;
        memgov_result_t *res = &((memgov_lease_msg_t *)data)->out;
        char holder[MG_HOLDER], mode[MG_HOLDER];
        safe_copy(holder, sizeof holder, req.holder[0] ? req.holder : "remote");
        safe_copy(mode, sizeof mode, req.mode[0] ? req.mode : "remote");
        memset(res, 0, sizeof *res);
        if (!caller_allowed(ctp)) { res->result = EPERM; safe_copy(res->message, sizeof res->message, "caller may not hold the control lease"); }
        else if (req.ms && (req.ms < 200 || req.ms > 60000)) { res->result = EINVAL; safe_copy(res->message, sizeof res->message, "lease must be 200..60000 ms (0 releases it)"); }
        else if (fenced_now(now)) {
            res->result = EBUSY;
            snprintf(res->message, sizeof res->message, "fenced: %s holds the control lease (epoch %llu)", lease.holder, (unsigned long long)lease.epoch);
        } else {
            int r = mg_lease_update(&lease, holder, mode, req.ms, now);
            if (r == MG_LEASE_GRANTED) emit_lease_event("lease", NULL, now, 0, 0);
            if (r == MG_LEASE_RELEASED) {
                char why[96];
                snprintf(why, sizeof why, "lease released by %s (%s)", holder, mode);
                lease_fallback(now, "lease_released", why);
            }
            snprintf(res->message, sizeof res->message, "%s %s/%s for %u ms", r == MG_LEASE_GRANTED ? "granted" : r == MG_LEASE_RENEWED ? "renewed" :
                     r == MG_LEASE_RELEASED ? "released" : "no lease", holder, mode, req.ms);
            res->applied = r != MG_LEASE_NONE;
        }
        out = sizeof(memgov_result_t);
        break;
    }
    case (unsigned)DCMD_MEMGOV_LEASE2: {
        if (in < sizeof(memgov_lease2_t)) return EINVAL;
        memgov_lease2_t req = ((memgov_lease2_msg_t *)data)->in;
        memgov_lease2_reply_t *res = &((memgov_lease2_msg_t *)data)->out;
        char holder[MG_HOLDER], mode[MG_HOLDER];
        safe_copy(holder, sizeof holder, req.holder[0] ? req.holder : "remote");
        safe_copy(mode, sizeof mode, req.mode[0] ? req.mode : "remote");
        int err = 0, outcome = MG_L2_STALE;
        char msgtxt[96] = "";
        if (!caller_allowed(ctp)) { err = EPERM; snprintf(msgtxt, sizeof msgtxt, "caller may not hold the control lease"); }
        else if ((req.ms && (req.ms < 200 || req.ms > 60000)) || req.priority < 1 || req.priority > 9) {
            err = EINVAL;
            snprintf(msgtxt, sizeof msgtxt, "lease must be 200..60000 ms (0 releases it), priority 1..9");
        } else {
            int live = lease.active && now <= lease.expires_ns;
            uint32_t held = live ? (lease.fenced ? lease.priority : 0) : 0;
            /* Preemption: undo the old holder's changes before the new one takes over. */
            if (!req.epoch && !req.nonce && req.ms && live && req.priority > held) {
                char why[96];
                snprintf(why, sizeof why, "lease preempted by %s (priority %u > %u)", holder, req.priority, held);
                lease_fallback(now, "lease_preempted", why);
            }
            outcome = mg_lease2_update(&lease, holder, mode, req.priority, req.ms, req.epoch, req.nonce, next_nonce(), now);
            if (outcome == MG_L2_GRANTED || outcome == MG_L2_PREEMPTED) emit_lease_event(outcome == MG_L2_GRANTED ? "lease" : "lease_preempt", NULL, now, 0, 0);
            if (outcome == MG_L2_RELEASED) {
                char why[96];
                snprintf(why, sizeof why, "lease released by %s (%s)", holder, mode);
                lease_fallback(now, "lease_released", why);
            }
            if (outcome == MG_L2_BUSY) err = EBUSY;
            if (outcome == MG_L2_STALE) err = ESTALE;
            snprintf(msgtxt, sizeof msgtxt, "%s: holder %s (priority %u, epoch %llu)", mg_l2_names[outcome], lease.active ? lease.holder : "-",
                     lease.active ? lease.priority : 0, (unsigned long long)lease.epoch);
        }
        memset(res, 0, sizeof *res);
        res->result = err;
        res->outcome = (uint32_t)outcome;
        if (!err && outcome != MG_L2_RELEASED) { res->epoch = lease.epoch; res->nonce = lease.nonce; }
        res->holder_priority = lease.active ? lease.priority : 0;
        res->ms_left = lease.active && lease.expires_ns > now ? (uint32_t)((lease.expires_ns - now) / MG_MS) : 0;
        safe_copy(res->holder, sizeof res->holder, lease.active ? lease.holder : "");
        safe_copy(res->message, sizeof res->message, msgtxt);
        out = sizeof *res;
        break;
    }
    case (unsigned)DCMD_MEMGOV_COMMAND: {
        if (in < sizeof(memgov_command_t)) return EINVAL;
        memgov_command_t req = ((memgov_command_msg_t *)data)->in;
        memgov_result_t *res = &((memgov_command_msg_t *)data)->out;
        char source[17], reason[97], glob[MG_NAME], msgtxt[160] = "";
        safe_copy(source, sizeof source, req.source[0] ? req.source : "controller");
        safe_copy(reason, sizeof reason, req.reason);
        safe_copy(glob, sizeof glob, req.glob);
        int err = 0, applied = 0;
        if (!caller_allowed(ctp)) { err = EPERM; snprintf(msgtxt, sizeof msgtxt, "caller may not send control commands"); }
        else if (!lease.active || !lease.fenced) { err = EPERM; snprintf(msgtxt, sizeof msgtxt, "no fenced lease is held: acquire one first"); }
        else if (!mg_lease_token_ok(&lease, req.epoch, req.nonce, now)) {
            err = ESTALE;
            snprintf(msgtxt, sizeof msgtxt, "stale token: lease epoch is %llu (holder %s)", (unsigned long long)lease.epoch, lease.holder);
        } else if (req.ttl_ms < 100 || req.ttl_ms > 10000) { err = EINVAL; snprintf(msgtxt, sizeof msgtxt, "ttl_ms must be 100..10000"); }
        else if (!req.basis_t_ns || req.basis_t_ns > now || now - req.basis_t_ns > (uint64_t)req.ttl_ms * MG_MS) {
            err = ESTALE;
            snprintf(msgtxt, sizeof msgtxt, "decision based on state %lld ms old, ttl %u ms", req.basis_t_ns && req.basis_t_ns <= now ?
                     (long long)((now - req.basis_t_ns) / MG_MS) : -1ll, req.ttl_ms);
        } else if (dry_run) { err = EPERM; snprintf(msgtxt, sizeof msgtxt, "dry-run: nothing is enforced"); }
        else if (req.op == MEMGOV_OP_PING) snprintf(msgtxt, sizeof msgtxt, "pong");
        else if (req.op == MEMGOV_OP_SET_TIER) {
            uint32_t old = (req.cls >= 0 && req.cls < MG_NCLASS) ? cfg.tier[req.cls] : 0;
            err = mg_remote_set_tier(&cfg, &st, req.cls, req.tier, 0, now, msgtxt, sizeof msgtxt);
            if (!err && old != cfg.tier[req.cls]) {
                char buf[768];
                jbuf j;
                record_begin(&j, buf, sizeof buf, "decision", now_ns());
                jb(&j, ",\"source\":\"%s\",\"trigger\":\"command\",\"action\":\"class_tier\",\"pid\":0,\"class\":\"%s\",\"old\":%u,\"new\":%u,\"epoch\":%llu,\"reason\":",
                   source, mg_class_names[req.cls], old, cfg.tier[req.cls], (unsigned long long)lease.epoch);
                jb_str(&j, reason);
                jb(&j, ",\"applied\":true,\"dry_run\":false,\"error\":\"\",\"trigger_t_ns\":%llu,\"latency_ns\":0", (unsigned long long)now);
                record_end(&j, "decision");
                run_rules(now, "command", now);
                applied = 1;
            }
        } else if (req.op == MEMGOV_OP_SET_CAP) {
            int i = find_proc(req.cap.pid);
            if (i < 0 || !req.cap.start_ns || mg_read_start_ns(req.cap.pid) != req.cap.start_ns) err = ESTALE;
            else {
                recheck_name(i);
                mg_proc *p = &procs[i];
                long long used = value_now(qs[i].read_id);
                if (p->protected_ || (p->cls != MG_NORMAL && p->cls != MG_BACKGROUND) || mg_budget(p) ||
                    (p->cap && p->cap_reason != MG_CAP_REMOTE)) err = EPERM;
                else if (p->cls != req.cls || p->cap != req.cap.expected_cap ||
                         mg_crc32(p->name, strlen(p->name)) != req.cap.name_crc) err = ESTALE;
                else if (used < 0 || req.bytes > st.total || (req.bytes &&
                         (req.bytes < cfg.cap_min || req.bytes < (uint64_t)used))) err = EINVAL;
                else {
                    mg_action action;
                    int has = 0;
                    err = mg_remote_set_proc(&cfg, &st, p, -1, (int64_t)req.bytes, 0, now, &action, &has, msgtxt, sizeof msgtxt);
                    if (!err && has) { apply_action(&action, source, "command", now, reason); applied = 1; }
                }
            }
            if (err && !msgtxt[0]) snprintf(msgtxt, sizeof msgtxt, "cap preflight rejected: %s", strerror(err));
        } else if (req.op == MEMGOV_OP_RECLAIM) {
            int okglob = glob[0] && !mgr_only_wildcards(glob);
            for (const char *q = glob; *q && okglob; ++q) okglob = strchr("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-*?+", *q) != NULL;
            if (!okglob) { err = EINVAL; snprintf(msgtxt, sizeof msgtxt, "reclaim needs a process pattern that names processes"); }
            else if (!req.bytes || req.bytes > st.total * cfg.grant_max_pct / 100) { err = EINVAL; snprintf(msgtxt, sizeof msgtxt, "reclaim size must be 1..grant.max_pct of RAM"); }
            else {
                char src[24];
                snprintf(src, sizeof src, "cmd:%s", source);
                int asked = proactive_reclaim(req.bytes, 0, glob, -1, src, now);
                snprintf(msgtxt, sizeof msgtxt, asked ? "asked %d donors" : "no eligible donor (cooperative, declared reclaimable, not busy)", asked);
                applied = asked > 0;
            }
        } else { err = EINVAL; snprintf(msgtxt, sizeof msgtxt, "unknown op %u", req.op); }
        if (err) {
            char why[300];
            snprintf(why, sizeof why, "%s%s%s", msgtxt, reason[0] ? " | " : "", reason);
            decision_reject(source, req.op == MEMGOV_OP_SET_TIER ? "set_tier" : req.op == MEMGOV_OP_RECLAIM ? "reclaim" : "command", 0, why, err);
        }
        memset(res, 0, sizeof *res);
        res->result = err;
        res->applied = (uint32_t)applied;
        safe_copy(res->message, sizeof res->message, msgtxt);
        out = sizeof(memgov_result_t);
        break;
    }
    case (unsigned)DCMD_MEMGOV_RULES: {
        if (in < offsetof(memgov_rules_load_t, text)) return EINVAL;
        memgov_rules_load_t *req = &((memgov_rules_msg_t *)data)->in;
        static char text[MEMGOV_RULES_TEXT + 1];
        size_t len = req->len < MEMGOV_RULES_TEXT ? req->len : MEMGOV_RULES_TEXT;
        if (in < offsetof(memgov_rules_load_t, text) + len) return EINVAL;
        memcpy(text, req->text, len);
        text[len] = 0;
        uint64_t epoch = req->epoch, nonce = req->nonce;
        int err = 0;
        char msgtxt[148] = "";
        static mgr_set next;
        if (!caller_allowed(ctp)) { err = EPERM; snprintf(msgtxt, sizeof msgtxt, "caller may not load rules"); }
        else if (fenced_now(now) && !mg_lease_token_ok(&lease, epoch, nonce, now)) {
            err = EBUSY;
            snprintf(msgtxt, sizeof msgtxt, "fenced: only the lease holder (%s, epoch %llu) may load rules", lease.holder, (unsigned long long)lease.epoch);
        } else if (!mgr_parse_set(&next, text, 0, msgtxt, sizeof msgtxt)) err = EINVAL;
        else if (next.version <= rules.version && rules.nrules) {
            err = ESTALE;
            snprintf(msgtxt, sizeof msgtxt, "set version %u is not newer than %u", next.version, rules.version);
        } else if (!mgr_activation_ok(&next, &rules, msgtxt, sizeof msgtxt)) err = EPERM;
        memgov_rules_reply_t *res = &((memgov_rules_msg_t *)data)->out;
        if (err) {
            decision_reject("rules", "load_rules", 0, msgtxt, err);
        } else {
            rules_install(&next, fenced_now(now) ? lease.holder : "local", now);
            snprintf(msgtxt, sizeof msgtxt, "ruleset %u installed: %d rules", rules.version, rules.nrules);
        }
        memset(res, 0, sizeof *res);
        res->result = err;
        res->set_version = rules.version;
        res->nrules = (uint32_t)rules.nrules;
        safe_copy(res->message, sizeof res->message, msgtxt);
        out = sizeof *res;
        break;
    }
    case (unsigned)DCMD_MEMGOV_PLATFORM: {
        memgov_platform_t *p = data;
        size_t len = strlen(platform_json);
        memset(p, 0, sizeof *p);
        memcpy(p->json, platform_json, len < sizeof p->json - 1 ? len : sizeof p->json - 1);
        p->len = (uint32_t)strlen(p->json);
        out = sizeof *p;
        break;
    }
    case (unsigned)DCMD_MEMGOV_RULES_STATUS: {
        memgov_rules_status_t *r = data;
        memset(r, 0, sizeof *r);
        r->set_version = rules.version;
        r->nrules = (uint32_t)rules.nrules;
        for (int k = 0; k < rules.nrules && k < 32; ++k) {
            const mgr_rule *x = &rules.r[k];
            safe_copy(r->r[k].id, sizeof r->r[k].id, x->id);
            r->r[k].version = x->version; r->r[k].mode = x->mode; r->r[k].origin = x->origin; r->r[k].hash = x->hash;
            r->r[k].evals = x->evals; r->r[k].fires = x->fires; r->r[k].shadow_fires = x->shadow_fires; r->r[k].demotions = x->demotions;
            r->r[k].last_fire_ms_ago = x->last_fire_ns ? (uint32_t)((now - x->last_fire_ns) / MG_MS) : 0xffffffffu;
        }
        out = sizeof *r;
        break;
    }
    case (unsigned)DCMD_MEMGOV_POLICY: {
        /* The caller's own policy, made current first: its name (it may have just exec'd), its
         * private memory and the rules (which apply its tier and budget). */
        int pid = ctp->info.pid;
        int i = find_proc(pid);
        if (i < 0) i = add_proc(pid, now, "process_found");
        if (i < 0) return ESRCH;
        recheck_name(i);
        long long v = value_now(qs[i].read_id);
        if (v >= 0) mg_hist_push(&procs[i], now, (uint64_t)v);
        run_rules(now, "request", now);
        i = find_proc(pid);
        if (i < 0) return ESRCH;
        memgov_policy_t *pol = data;
        memset(pol, 0, sizeof *pol);
        mg_proc *p = &procs[i];
        pol->cls = p->protected_ ? MEMGOV_CLASS_UNMANAGED : p->cls;
        pol->level = (uint32_t)st.level;
        pol->enforced = !dry_run;
        if (!dry_run) {
            pol->tier = p->tier_set ? p->tier_applied : 0;
            pol->budget_bytes = p->budget;
            pol->cap_bytes = p->cap;
        }
        pol->private_bytes = p->priv;
        pol->grant_bytes = dry_run ? 0 : qs[i].granted;
        out = sizeof *pol;
        break;
    }
    case (unsigned)DCMD_MEMGOV_REQUEST: {
        if (in < sizeof(memgov_request_t)) return EINVAL;
        if (grant_request(ctp, (memgov_request_msg_t *)data, now)) return _RESMGR_NOREPLY;
        out = sizeof(memgov_grant_t);
        break;
    }
    case (unsigned)DCMD_MEMGOV_RECLAIM_INFO: {
        memgov_reclaim_t *r = data;
        memset(r, 0, sizeof *r);
        int i = find_proc(ctp->info.pid);
        if (i >= 0 && qs[i].rc_id) {
            r->id = qs[i].rc_id;
            r->bytes = qs[i].rc_bytes;
            r->deadline_ms = qs[i].rc_deadline > now ? (uint32_t)((qs[i].rc_deadline - now) / MG_MS) : 0;
        }
        out = sizeof *r;
        break;
    }
    case (unsigned)DCMD_MEMGOV_RECLAIM_ACK: {
        if (in < sizeof(memgov_ack_t)) return EINVAL;
        grant_ack(ctp->info.pid, (memgov_ack_t *)data, now);
        break;
    }
    case (unsigned)DCMD_MEMGOV_STREAM: {
        uint32_t backlog = in >= sizeof(memgov_stream_t) ? ((memgov_stream_t *)data)->backlog : 0;
        uint64_t avail = ring_next - ring_oldest();
        o->stream = 1;
        o->next_seq = ring_next - (backlog < avail ? backlog : avail);
        break;
    }
    default:
        return ENOSYS;
    }
    memset(&msg->o, 0, sizeof msg->o);
    msg->o.nbytes = (uint32_t)out;
    return _RESMGR_PTR(ctp, &msg->o, sizeof msg->o + out);
}

/* ---------- setup ---------- */

static void on_signal(int sig) { (void)sig; stop_requested = 1; }

static int load_config(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) { fprintf(stderr, "memgov: cannot open %s: %s\n", path, strerror(errno)); return 0; }
    char line[256], err[160];
    int lineno = 0, ok = 1;
    while (fgets(line, sizeof line, f)) {
        lineno++;
        /* ruleset=<path>: the target's validated learned rules (memgov_rules.h), loaded at start */
        if (strncmp(line, "ruleset=", 8) == 0) {
            static char rpath[200];
            safe_copy(rpath, sizeof rpath, line + 8);
            mg_trim(rpath);
            if (!ruleset_path) ruleset_path = rpath[0] ? rpath : NULL;
            continue;
        }
        if (!mg_config_line(&cfg, line, err, sizeof err)) { fprintf(stderr, "memgov: %s:%d: %s\n", path, lineno, err); ok = 0; }
    }
    fclose(f);
    return ok;
}

static void enumerate_processes(uint64_t now) {
    DIR *d = opendir("/proc");
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        char *end;
        long pid = strtol(e->d_name, &end, 10);
        if (*end || pid <= 0) continue;
        add_proc((int)pid, now, "process_found");
    }
    closedir(d);
}

static uint64_t read_total_bytes(void) {
    FILE *f = fopen("/proc/vm/stats", "r");
    if (!f) return 0;
    char line[160];
    unsigned long long pages = 0;
    while (fgets(line, sizeof line, f))
        if (strncmp(line, "page_count=", 11) == 0) { pages = strtoull(line + 11, NULL, 0); break; }
    fclose(f);
    return pages * (uint64_t)page_size;
}

static int arm_level_triggers(void) {
    struct { uint32_t pct; unsigned dir; } pts[4] = {
        { cfg.low_enter_pct, PROCMGR_VALUE_TRIGGER_DOWN }, { cfg.low_exit_pct, PROCMGR_VALUE_TRIGGER_UP },
        { cfg.crit_enter_pct, PROCMGR_VALUE_TRIGGER_DOWN }, { cfg.crit_exit_pct, PROCMGR_VALUE_TRIGGER_UP },
    };
    for (int k = 0; k < 4; ++k) {
        struct sigevent ev;
        if (make_pulse(&ev, CODE_FREE, k, 0) == -1) return -1;
        if (procmgr_value_notify_add(PROCMGR_VALUE_FREE_MEM | pts[k].dir, 0, total_bytes * pts[k].pct / 100, &ev) == -1) return -1;
    }
    return 0;
}

static int arm_process_events(void) {
    struct sigevent cev, dev, fev;
    if (make_pulse(&cev, CODE_CREATE, 0, 1) == -1 || procmgr_event_notify_add(PROCMGR_EVENT_PROCESS_CREATE, &cev) == -1) return -1;
    if (make_pulse(&dev, CODE_DEATH, 0, 1) == -1 || procmgr_event_notify_add(PROCMGR_EVENT_PROCESS_DEATH, &dev) == -1) return -1;
    if (make_pulse(&fev, CODE_CONTIG, 0, 0) == 0) procmgr_event_notify_add(PROCMGR_EVENT_CONTIG_ALLOC_FAIL, &fev);
    return 0;
}

static int start_timer(void) {
    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, self_coid, prio, CODE_TICK, 0);
    timer_t tid;
    if (timer_create(CLOCK_MONOTONIC, &ev, &tid) == -1) {
        if (MsgRegisterEvent(&ev, SYSMGR_COID) == -1 || timer_create(CLOCK_MONOTONIC, &ev, &tid) == -1) return -1;
    }
    struct itimerspec its;
    its.it_value.tv_sec = interval_ms / 1000;
    its.it_value.tv_nsec = (long)(interval_ms % 1000) * 1000000L;
    its.it_interval = its.it_value;
    return timer_settime(tid, 0, &its, NULL);
}

static void usage(void) {
    fprintf(stderr, "usage: memgov [-c config] [-i interval_ms] [-n] [-k] [-v] [-p priority] [-s state_file] [-R restart_note] [-r ruleset] [-I identify]\n"
                    "  -n dry-run (decide and log, change nothing)   -k keep limits on exit\n"
                    "  -I the memgov-identify program (default: next to memgov; \"\" to skip PCI evidence)\n");
}

/* ---------- platform: where does this target run? ---------- */


/* Runs memgov-identify once, before memgov registers (it needs libpci, which a static memgov
 * cannot load), and classifies its evidence here with the same code (mg_platform.h). Bounded to
 * 5 s. Without the helper, memgov still reads CPUID and the system page itself: the result is then
 * "unknown" with the reason, never a guess. */
static void probe_platform(const char *helper) {
    static mgp_evidence e;
    static char out[16384];
    char why[96] = "";
    size_t n = 0;
    if (!helper || !helper[0]) snprintf(why, sizeof why, "memgov-identify not used (-I \"\")");
    else if (access(helper, X_OK) != 0) snprintf(why, sizeof why, "memgov-identify not found at %s", helper);
    else {
        int fds[2];
        pid_t child = -1;
        if (pipe(fds) == 0) {
            posix_spawn_file_actions_t fa;
            posix_spawn_file_actions_init(&fa);
            posix_spawn_file_actions_adddup2(&fa, fds[1], STDOUT_FILENO);
            posix_spawn_file_actions_addclose(&fa, fds[0]);
            char *args[] = { (char *)helper, "--json", NULL };
            extern char **environ;
            if (posix_spawn(&child, helper, &fa, NULL, args, environ) != 0) child = -1;
            posix_spawn_file_actions_destroy(&fa);
            close(fds[1]);
            uint64_t deadline = now_ns() + 5000 * MG_MS;
            while (child > 0 && n < sizeof out - 1) {
                uint64_t t = now_ns();
                if (t >= deadline) break;
                struct pollfd pfd = { .fd = fds[0], .events = POLLIN };
                if (poll(&pfd, 1, (int)((deadline - t) / MG_MS) + 1) <= 0) break;
                ssize_t k = read(fds[0], out + n, sizeof out - 1 - n);
                if (k <= 0) break;
                n += (size_t)k;
            }
            close(fds[0]);
            if (child > 0) {
                /* end of output normally means it is exiting: reap it, within what is left of the 5 s */
                int st = 0, done = 0;
                while (!(done = waitpid(child, &st, WNOHANG) == child) && now_ns() < deadline) usleep(10000);
                if (!done) { kill(child, SIGKILL); waitpid(child, &st, 0); snprintf(why, sizeof why, "memgov-identify did not finish in 5 s"); n = 0; }
                else if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) { snprintf(why, sizeof why, "memgov-identify failed (status %d)", st); n = 0; }
            } else snprintf(why, sizeof why, "cannot start %s", helper);
        } else snprintf(why, sizeof why, "pipe: %s", strerror(errno));
    }
    out[n] = 0;
    if (n == 0 || mgp_parse(out, n, &e) != 0) {
        if (!why[0]) snprintf(why, sizeof why, "memgov-identify gave no usable evidence");
        memset(&e, 0, sizeof e);
        mgp_collect_cpuid(&e);
        mgp_collect_syspage(&e);
        snprintf(e.pci_error, sizeof e.pci_error, "%s", why);
    }
    static mgp_result r;
    mgp_classify(&e, &r);
    platform_detected = mgp_names[r.detected];
    mw_buf w;
    mw_init(&w, platform_json, sizeof platform_json);
    mgp_json(&w, &e, &r);
    if (w.overflow) snprintf(platform_json, sizeof platform_json, "{\"probe\":\"%s\",\"detected\":\"%s\",\"reasons\":[\"report too large\"]}", MGP_VERSION, platform_detected);
    snprintf(platform_full, sizeof platform_full, "%s", platform_json);
}

int main(int argc, char **argv) {
    const char *config_path = NULL;
    int opt;
    mg_config_default(&cfg);
    const char *identify = NULL;
    char identify_default[PATH_MAX];
    while ((opt = getopt(argc, argv, "c:i:nkvp:s:R:r:I:h")) != -1) {
        switch (opt) {
        case 'c': config_path = optarg; break;
        case 'I': identify = optarg; break;
        case 'r': ruleset_path = optarg[0] ? optarg : NULL; break;
        case 'i': interval_ms = (unsigned)atoi(optarg); break;
        case 'n': dry_run = 1; break;
        case 'k': keep_limits = 1; break;
        case 'v': verbose = 1; break;
        case 'p': prio = atoi(optarg); break;
        case 's': state_path = optarg[0] ? optarg : NULL; break;
        case 'R': restart_note = optarg; break;
        default: usage(); return opt == 'h' ? 0 : 2;
        }
    }
    if (interval_ms < 50 || interval_ms > 10000) { fprintf(stderr, "memgov: interval must be 50..10000 ms\n"); return 2; }
    if (config_path && !load_config(config_path)) return 2;
    char err[160];
    if (!mg_config_validate(&cfg, err, sizeof err)) { fprintf(stderr, "memgov: invalid configuration: %s\n", err); return 2; }
    mg_config_commit(&cfg, base_tier);

    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGHUP, SIG_IGN);
    signal(SIGPIPE, SIG_IGN);
    if (!identify) {
        /* next to this program: memgov-guard and the scripts start it as ./memgov or by full path */
        const char *slash = strrchr(argv[0], '/');
        snprintf(identify_default, sizeof identify_default, "%.*s/memgov-identify", slash ? (int)(slash - argv[0]) : 1, slash ? argv[0] : ".");
        identify = identify_default;
    }
    probe_platform(identify);
    page_size = sysconf(_SC_PAGESIZE);
    struct sched_param sp = { .sched_priority = prio };
    if (pthread_setschedparam(pthread_self(), SCHED_RR, &sp) != 0) fprintf(stderr, "memgov: cannot set priority %d\n", prio);

    dpp = dispatch_create_channel(-1, DISPATCH_FLAG_NOLOCK);
    if (!dpp) { perror("memgov: dispatch_create_channel"); return 1; }
    resmgr_attr_t rattr;
    memset(&rattr, 0, sizeof rattr);
    rattr.nparts_max = 4;
    rattr.msg_max_size = 12288;         /* DCMD_MEMGOV_RULES carries up to 10 KiB of ruleset text */
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &cfuncs, _RESMGR_IO_NFUNCS, &iofuncs);
    iofuncs.read = mg_read;
    iofuncs.devctl = mg_devctl;
    iofunc_attr_init(&attr, S_IFCHR | 0666, NULL, NULL);
    attr.mount = &mountpoint;
    if (resmgr_attach(dpp, &rattr, MEMGOV_PATH, _FTYPE_ANY, 0, &cfuncs, &iofuncs, &attr) == -1) {
        fprintf(stderr, "memgov: cannot register %s: %s (run as root)\n", MEMGOV_PATH, strerror(errno));
        return 1;
    }
    int codes[] = { CODE_TICK, CODE_FREE, CODE_CREATE, CODE_DEATH, CODE_GROW, CODE_CONTIG };
    for (size_t k = 0; k < sizeof codes / sizeof codes[0]; ++k)
        if (pulse_attach(dpp, 0, codes[k], on_pulse, NULL) == -1) { perror("memgov: pulse_attach"); return 1; }
    self_coid = message_connect(dpp, MSG_FLAG_SIDE_CHANNEL);
    if (self_coid == -1) { perror("memgov: message_connect"); return 1; }

    total_bytes = read_total_bytes();
    governor_start_ns = mg_read_start_ns(getpid());
    {
        int rfd = open("/dev/urandom", O_RDONLY);
        if (rfd == -1 || read(rfd, &nonce_state, sizeof nonce_state) != (ssize_t)sizeof nonce_state) nonce_state = now_ns() ^ ((uint64_t)getpid() << 32);
        if (rfd != -1) close(rfd);
    }
    free_id = value_read_handle(PROCMGR_VALUE_FREE_MEM, 0);
    if (!total_bytes || free_id == -1) { fprintf(stderr, "memgov: cannot read system memory\n"); return 1; }
    st.total = total_bytes;
    st.free = (uint64_t)value_now(free_id);
    st.level = MG_OK;
    uint64_t now = now_ns();
    st.level_ns = now;
    if (arm_level_triggers() == -1) { perror("memgov: free-memory triggers"); return 1; }
    if (arm_process_events() == -1) { perror("memgov: process events"); return 1; }

    {
        static char buf[LINE_CAP];          /* the config with all its rules can be long */
        jbuf j;
        record_begin(&j, buf, sizeof buf, "event", now);
        jb(&j, ",\"kind\":\"start\",\"pid\":%d,\"version\":%d,\"dry_run\":%s,\"interval_ms\":%u,\"total\":%llu,\"page_size\":%ld",
           (int)getpid(), MEMGOV_API_VERSION, dry_run ? "true" : "false", interval_ms, (unsigned long long)total_bytes, page_size);
        jb(&j, ",\"config\":{\"tiers\":{\"normal\":%u,\"background\":%u},\"tier_bounds\":{\"normal\":[%u,%u],\"background\":[%u,%u]}",
           cfg.tier[MG_NORMAL], cfg.tier[MG_BACKGROUND], cfg.tier_min[MG_NORMAL], cfg.tier_max[MG_NORMAL], cfg.tier_min[MG_BACKGROUND], cfg.tier_max[MG_BACKGROUND]);
        jb(&j, ",\"levels_pct_free\":{\"low\":%u,\"low_exit\":%u,\"critical\":%u,\"critical_exit\":%u}", cfg.low_enter_pct, cfg.low_exit_pct,
           cfg.crit_enter_pct, cfg.crit_exit_pct);
        jb(&j, ",\"grant\":{\"reserve_pct\":%u,\"max_pct\":%u}", cfg.grant_reserve_pct, cfg.grant_max_pct);
        jb(&j, ",\"leak\":{\"window_ms\":%llu,\"growth\":%llu},\"rules\":[", (unsigned long long)(cfg.leak_window_ns / MG_MS), (unsigned long long)cfg.leak_growth);
        for (int r = 0; r < cfg.nrules; ++r) {
            jb(&j, "%s{\"pattern\":", r ? "," : "");
            jb_str(&j, cfg.rules[r].pattern);
            jb(&j, ",\"class\":\"%s\",\"killable\":%d,\"budget\":%llu}", mg_class_names[cfg.rules[r].cls], cfg.rules[r].killable,
               (unsigned long long)cfg.rules[r].budget);
        }
        jb(&j, "]}");
        if (restart_note) { jb(&j, ",\"restart_note\":"); jb_str(&j, restart_note); }
        jb(&j, ",\"platform\":\"%s\"", platform_detected);
        jb(&j, ",\"state_file\":");
        jb_str(&j, state_path ? state_path : "");
        jb(&j, ",\"ruleset_file\":");
        jb_str(&j, ruleset_path ? ruleset_path : "");
        record_end(&j, "event");
    }
    {
        static char buf[LINE_CAP];
        jbuf j;
        record_begin(&j, buf, sizeof buf, "event", now);
        jb(&j, ",\"kind\":\"platform\",\"pid\":%d,\"platform\":%s", (int)getpid(), platform_full);
        record_end(&j, "event");
    }
    int stale = recover_stale_limits(now);
    enumerate_processes(now);
    load_ruleset_file(now);
    run_rules(now, "start", now);
    if (start_timer() == -1) { perror("memgov: timer"); return 1; }
    fprintf(stdout, "memgov: %s on %s, %u ms sampling, %llu bytes RAM, %d processes%s\n", dry_run ? "dry-run" : "enforcing",
            MEMGOV_PATH, interval_ms, (unsigned long long)total_bytes, nprocs, stale ? ", cleared stale limits left by a previous memgov" : "");
    fflush(stdout);

    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    if (!ctp) { perror("memgov: dispatch_context_alloc"); return 1; }
    while (!stop_requested) {
        dispatch_context_t *c = dispatch_block(ctp);
        if (!c) {
            if (errno == EINTR) continue;
            perror("memgov: dispatch_block");
            break;
        }
        ctp = c;
        dispatch_handler(ctp);
    }
    restore_limits();
    fprintf(stdout, "memgov: stopped%s\n", dry_run || keep_limits ? "" : ", limits restored");
    return 0;
}
