// Checks, on a running QNX 8.0 target, the memory primitives a policy service would build on:
// when RAM is committed, what RLIMIT_DATA enforces, the procmgr value/event notifications,
// and what an ordinary (non-root) user is allowed to do with them.
//
// Every check prints one "RESULT <name>: ..." line. Checks that need abilities this user lacks
// print the errno they got instead of failing. The probe holds at most 64 MiB at a time and
// releases everything before it exits.
#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <sys/procmgr.h>
#include <sys/resource.h>
#include <sys/wait.h>

#define MIB (1024ull * 1024ull)

enum { CODE_CREATE = _PULSE_CODE_MINAVAIL, CODE_DEATH, CODE_FREE_DOWN, CODE_FREE_UP };

static int chid = -1, coid = -1;
static long page_size = 4096;

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

// Reads one "key=0x..." page counter from /proc/vm/stats or /proc/<pid>/vmstat. Returns -1 if absent.
static long long read_pages(const char *path, const char *key) {
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    char line[256];
    long long value = -1;
    size_t n = strlen(key);
    while (fgets(line, sizeof line, f)) {
        if (strncmp(line, key, n) == 0 && line[n] == '=') {
            value = strtoll(line + n + 1, NULL, 0);
            break;
        }
    }
    fclose(f);
    return value;
}

static long long sys_pages(const char *key) { return read_pages("/proc/vm/stats", key); }

static long long self_pages(const char *key) {
    char path[64];
    snprintf(path, sizeof path, "/proc/%d/vmstat", (int)getpid());
    return read_pages(path, key);
}

// Bytes from a page count, keeping -1 (unavailable) as -1.
static long long bytes(long long pages) { return pages < 0 ? -1 : pages * page_size; }

// A read-only value handle (no trigger bits). Returns -1 and sets errno on failure.
static int value_handle(unsigned type, int sub_id, int *registered) {
    struct sigevent ev;
    SIGEV_NONE_INIT(&ev);
    *registered = 0;
    int id = procmgr_value_notify_add(type, sub_id, 0, &ev);
    if (id == -1 && MsgRegisterEvent(&ev, SYSMGR_COID) == 0) {
        *registered = 1;
        id = procmgr_value_notify_add(type, sub_id, 0, &ev);
    }
    return id;
}

// Current value of a value handle; -1 when unavailable.
static long long value_of(int id) {
    if (id == -1) return -1;
    errno = 0;
    uint64_t v = procmgr_value_current(id);
    return (v == ~(uint64_t)0 && errno) ? -1 : (long long)v;
}

// One-shot read of a value (creates and deletes a handle).
static long long value_once(unsigned type, int sub_id, int *err) {
    int registered;
    int id = value_handle(type, sub_id, &registered);
    if (id == -1) { *err = errno; return -1; }
    long long v = value_of(id);
    *err = v == -1 ? errno : 0;
    procmgr_event_notify_delete(id);
    return v;
}

// A registered, updateable pulse event delivered to our private channel.
static int pulse_event(int code, struct sigevent *ev) {
    SIGEV_PULSE_INIT(ev, coid, SIGEV_PULSE_PRIO_INHERIT, code, 0);
    SIGEV_MAKE_UPDATEABLE(ev);
    return MsgRegisterEvent(ev, SYSMGR_COID);
}

// Waits up to timeout_ms for a pulse with one of the two codes. Returns the code or -1 on timeout.
static int wait_pulse(int want_a, int want_b, unsigned timeout_ms, struct _pulse *out, uint64_t *at_ns) {
    uint64_t deadline = now_ns() + (uint64_t)timeout_ms * 1000000ull;
    for (;;) {
        uint64_t now = now_ns();
        if (now >= deadline) return -1;
        uint64_t left = deadline - now;
        TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_RECEIVE, NULL, &left, NULL);
        if (MsgReceivePulse(chid, out, sizeof *out, NULL) == -1) return -1;
        if (out->code == want_a || out->code == want_b) {
            if (at_ns) *at_ns = now_ns();
            return out->code;
        }
    }
}

static void drain_pulses(void) {
    struct _pulse p;
    while (wait_pulse(-100, -100, 1, &p, NULL) != -1) {}
}

static const char *limit_text(rlim_t v, char *buf, size_t n) {
    if (v == RLIM_INFINITY) return "inf";
    snprintf(buf, n, "%llu", (unsigned long long)v);
    return buf;
}

static void print_limit(const char *name, int resource) {
    struct rlimit rl;
    char a[32], b[32];
    if (getrlimit(resource, &rl) == -1) printf("RESULT rlimit_%s: getrlimit failed: %s\n", name, strerror(errno));
    else printf("RESULT rlimit_%s: cur=%s max=%s\n", name, limit_text(rl.rlim_cur, a, sizeof a), limit_text(rl.rlim_max, b, sizeof b));
}

static void *map_anon(size_t size) {
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, NOFD, 0);
    return p == MAP_FAILED ? NULL : p;
}

int main(void) {
    page_size = sysconf(_SC_PAGESIZE);
    chid = ChannelCreate(_NTO_CHF_PRIVATE);
    coid = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, _NTO_COF_CLOEXEC);
    if (chid == -1 || coid == -1) { perror("channel"); return 1; }
    printf("RESULT identity: pid=%d uid=%d euid=%d page_size=%ld\n", (int)getpid(), (int)getuid(), (int)geteuid(), page_size);

    // 1. Limits and thresholds in force.
    print_limit("DATA", RLIMIT_DATA);
    print_limit("AS", RLIMIT_AS);
    print_limit("FREEMEM", RLIMIT_FREEMEM);
    errno = 0;
    long rct = sysconf(_SC_RCT_MEM);
    printf("RESULT sc_rct_mem: %ld%s%s\n", rct, rct == -1 && errno ? " errno=" : "", rct == -1 && errno ? strerror(errno) : "");

    // 2. Free-memory sources compared.
    int registered;
    int free_id = value_handle(PROCMGR_VALUE_FREE_MEM, 0, &registered);
    printf("RESULT value_free_mem_handle: %s (needed MsgRegisterEvent for SIGEV_NONE: %s)\n",
           free_id == -1 ? strerror(errno) : "ok", registered ? "yes" : "no");
    int err;
    long long free_resident = value_once(PROCMGR_VALUE_FREE_MEM, 1, &err);
    printf("RESULT free_sources_bytes: value_free_mem=%lld value_free_mem_sub1=%lld%s%s pages_free=%lld vmem_avail=%lld page_count=%lld\n",
           value_of(free_id), free_resident, free_resident == -1 ? " sub1_errno=" : "", free_resident == -1 ? strerror(err) : "",
           bytes(sys_pages("pages_free")), bytes(sys_pages("vmem_avail")), bytes(sys_pages("page_count")));
    int self_id = value_handle(PROCMGR_VALUE_PRIVATE_MEM, getpid(), &registered);
    printf("RESULT value_private_mem_self: %s\n", self_id == -1 ? strerror(errno) : "ok");
    char vm_path[64];
    snprintf(vm_path, sizeof vm_path, "/proc/%d/vmstat", (int)getpid());
    printf("RESULT proc_self_vmstat_readable: %s\n", self_pages("as_stats.rlimit_data") >= 0 ? "yes" : "no");

    // 3. Is memory committed at allocation time (wired) or on first touch?
    {
        const size_t size = 64 * MIB;
        long long f0 = value_of(free_id), v0 = bytes(sys_pages("vmem_avail")), p0 = value_of(self_id);
        long long d0 = bytes(self_pages("as_stats.rlimit_data")), r0 = bytes(self_pages("as_stats.rss"));
        unsigned char *block = malloc(size);
        long long f1 = value_of(free_id), v1 = bytes(sys_pages("vmem_avail")), p1 = value_of(self_id);
        long long d1 = bytes(self_pages("as_stats.rlimit_data")), r1 = bytes(self_pages("as_stats.rss"));
        if (block) for (size_t i = 0; i < size; i += (size_t)page_size) block[i] = 1;
        long long f2 = value_of(free_id), p2 = value_of(self_id), r2 = bytes(self_pages("as_stats.rss"));
        printf("RESULT wired_malloc_64MiB: ok=%s free_drop_at_malloc=%lld free_drop_at_touch=%lld vmem_avail_drop_at_malloc=%lld "
               "private_rise_at_malloc=%lld private_rise_at_touch=%lld\n",
               block ? "yes" : "no", f0 - f1, f1 - f2, v0 - v1, p1 - p0, p2 - p1);
        if (d0 >= 0 && d1 >= 0 && r0 >= 0 && r1 >= 0 && r2 >= 0)
            printf("RESULT wired_vmstat: rlimit_data_rise_at_malloc=%lld rss_rise_at_malloc=%lld rss_rise_at_touch=%lld\n", d1 - d0, r1 - r0, r2 - r1);
        else printf("RESULT wired_vmstat: unavailable (/proc/<pid>/vmstat not readable)\n");
        free(block);
        long long f3 = value_of(free_id);
        printf("RESULT free_after_free_64MiB: returned_to_system=%lld\n", f3 - f2);
    }

    // 4. What RLIMIT_DATA enforces, and whether it can go below current usage.
    {
        struct rlimit old;
        getrlimit(RLIMIT_DATA, &old);
        // Hold a real 32 MiB block, then set the limit 16 MiB below the usage that includes it.
        const size_t held_size = 32 * MIB;
        unsigned char *held = map_anon(held_size);
        if (held) memset(held, 1, held_size);
        long long usage = value_of(self_id);
        printf("RESULT data_usage_bytes: private_mem_with_32MiB_held=%lld\n", usage);
        struct rlimit below = old;
        below.rlim_cur = (rlim_t)(usage - (long long)(16 * MIB));
        int rc = setrlimit(RLIMIT_DATA, &below);
        printf("RESULT setrlimit_data_below_usage: %s (limit=%llu usage=%lld)\n", rc == 0 ? "accepted" : strerror(errno),
               (unsigned long long)below.rlim_cur, usage);
        if (rc == 0) {
            int still_usable = 1;
            if (held) { held[0] = 2; held[held_size - 1] = 2; still_usable = held[0] == 2; }
            long long after = value_of(self_id);
            void *p = map_anon(MIB);
            printf("RESULT below_usage_effect: held_memory_kept=%s private_mem_after=%lld new_1MiB_alloc=%s\n",
                   still_usable ? "yes" : "no", after, p ? "succeeded" : strerror(errno));
            if (p) munmap(p, MIB);
            if (held) { munmap(held, held_size); held = NULL; }
            p = map_anon(MIB);
            printf("RESULT after_release_below_limit: new_1MiB_alloc=%s private_mem=%lld\n", p ? "succeeded" : strerror(errno), value_of(self_id));
            if (p) munmap(p, MIB);
        }
        if (held) munmap(held, held_size);
        setrlimit(RLIMIT_DATA, &old);
        usage = value_of(self_id);
        struct rlimit cap = old;
        cap.rlim_cur = (rlim_t)(usage + 16 * MIB);
        rc = setrlimit(RLIMIT_DATA, &cap);
        printf("RESULT setrlimit_data_usage_plus_16MiB: %s (usage=%lld)\n", rc == 0 ? "accepted" : strerror(errno), usage);
        if (rc == 0) {
            void *big = map_anon(32 * MIB);
            int big_err = errno;
            void *small = map_anon(8 * MIB);
            int small_err = errno;
            unsigned char *heap = malloc(32 * MIB);
            int heap_err = errno;
            printf("RESULT data_cap_enforced: mmap_32MiB=%s mmap_8MiB=%s malloc_32MiB=%s\n",
                   big ? "succeeded" : strerror(big_err), small ? "succeeded" : strerror(small_err),
                   heap ? "succeeded" : strerror(heap_err));
            if (big) munmap(big, 32 * MIB);
            if (small) munmap(small, 8 * MIB);
            free(heap);
        }
        rc = setrlimit(RLIMIT_DATA, &old);
        printf("RESULT setrlimit_data_restore: %s\n", rc == 0 ? "ok" : strerror(errno));
        // Same question for RLIMIT_AS: 16 MiB while 32 MiB is mapped is certainly below usage.
        struct rlimit as_old, as_below;
        getrlimit(RLIMIT_AS, &as_old);
        held = map_anon(held_size);
        as_below = as_old;
        as_below.rlim_cur = 16 * MIB;
        rc = setrlimit(RLIMIT_AS, &as_below);
        printf("RESULT setrlimit_as_below_usage: %s\n", rc == 0 ? "accepted" : strerror(errno));
        if (rc == 0) {
            void *p = map_anon(MIB);
            printf("RESULT as_below_usage_effect: new_1MiB_alloc=%s\n", p ? "succeeded" : strerror(errno));
            if (p) munmap(p, MIB);
            setrlimit(RLIMIT_AS, &as_old);
        }
        if (held) munmap(held, held_size);
    }

    // 4c. RLIMIT_FREEMEM: a tier on total system usage, in tenths of a percent of total RAM.
    {
        struct rlimit old;
        getrlimit(RLIMIT_FREEMEM, &old);
        long long total = bytes(sys_pages("page_count")), free_now = value_of(free_id);
        long long used = total - free_now;
        // Tier just 32 MiB above the current system usage.
        rlim_t tier = (rlim_t)(((used + (long long)(32 * MIB)) * 1000 + total - 1) / total);
        long long tier_bytes = (long long)tier * total / 1000;
        struct rlimit lim = old;
        lim.rlim_cur = tier;
        int rc = setrlimit(RLIMIT_FREEMEM, &lim);
        printf("RESULT freemem_tier_set: %s tier=%llu (=%lld bytes) system_used=%lld headroom=%lld\n", rc == 0 ? "accepted" : strerror(errno),
               (unsigned long long)tier, tier_bytes, used, tier_bytes - used);
        if (rc == 0) {
            void *small = map_anon(8 * MIB);
            int small_err = errno;
            void *big = map_anon(64 * MIB);
            int big_err = errno;
            printf("RESULT freemem_tier_enforced: mmap_8MiB=%s mmap_64MiB_beyond_tier=%s\n",
                   small ? "succeeded" : strerror(small_err), big ? "succeeded" : strerror(big_err));
            if (small) munmap(small, 8 * MIB);
            if (big) munmap(big, 64 * MIB);
            rc = setrlimit(RLIMIT_FREEMEM, &old);
            printf("RESULT freemem_restore: %s\n", rc == 0 ? "ok" : strerror(errno));
        }
    }

    // 5. Process creation/death events, delivered with the pid.
    struct sigevent create_ev, death_ev;
    int create_reg = pulse_event(CODE_CREATE, &create_ev), death_reg = pulse_event(CODE_DEATH, &death_ev);
    int create_id = create_reg == -1 ? -1 : procmgr_event_notify_add(PROCMGR_EVENT_PROCESS_CREATE, &create_ev);
    int create_errno = errno;
    int death_id = death_reg == -1 ? -1 : procmgr_event_notify_add(PROCMGR_EVENT_PROCESS_DEATH, &death_ev);
    int death_errno = errno;
    printf("RESULT event_process_create: %s\n", create_id == -1 ? strerror(create_errno) : "registered");
    printf("RESULT event_process_death: %s\n", death_id == -1 ? strerror(death_errno) : "registered");

    // 6. Acting on another process of the same user, without extra abilities.
    {
        drain_pulses();
        uint64_t t_fork = now_ns();
        pid_t child = fork();
        if (child == 0) { pause(); _exit(0); }
        struct _pulse p;
        uint64_t t_event = 0;
        int got = create_id == -1 ? -1 : wait_pulse(CODE_CREATE, CODE_CREATE, 500, &p, &t_event);
        int match = got != -1 && p.value.sival_int == child;
        while (got != -1 && !match) {  // other processes may be created meanwhile
            got = wait_pulse(CODE_CREATE, CODE_CREATE, 500, &p, &t_event);
            match = got != -1 && p.value.sival_int == child;
        }
        printf("RESULT create_event_pid: %s child=%d latency_us=%.1f\n", match ? "matched" : "not received", (int)child,
               match ? (t_event - t_fork) / 1000.0 : -1.0);
        int child_err;
        long long child_priv = value_once(PROCMGR_VALUE_PRIVATE_MEM, child, &child_err);
        printf("RESULT value_private_mem_other_same_uid: %s\n", child_priv >= 0 ? "ok" : strerror(child_err));
        long long init_priv = value_once(PROCMGR_VALUE_PRIVATE_MEM, 1, &child_err);
        printf("RESULT value_private_mem_pid1: %s\n", init_priv >= 0 ? "ok" : strerror(child_err));
        char child_vm[64];
        snprintf(child_vm, sizeof child_vm, "/proc/%d/vmstat", (int)child);
        printf("RESULT proc_other_vmstat_readable: %s\n", read_pages(child_vm, "as_stats.rlimit_data") >= 0 ? "yes" : strerror(errno));
        struct rlimit got_rl, set_rl;
        int rc = prlimit(child, RLIMIT_DATA, NULL, &got_rl);
        printf("RESULT prlimit_get_other: %s\n", rc == 0 ? "ok" : strerror(errno));
        set_rl = got_rl;
        set_rl.rlim_cur = 256 * MIB;
        rc = prlimit(child, RLIMIT_DATA, &set_rl, NULL);
        printf("RESULT prlimit_set_other_same_uid: %s\n", rc == 0 ? "accepted" : strerror(errno));
        uint64_t t_kill = now_ns();
        kill(child, SIGTERM);
        got = death_id == -1 ? -1 : wait_pulse(CODE_DEATH, CODE_DEATH, 500, &p, &t_event);
        match = got != -1 && p.value.sival_int == child;
        while (got != -1 && !match) {
            got = wait_pulse(CODE_DEATH, CODE_DEATH, 500, &p, &t_event);
            match = got != -1 && p.value.sival_int == child;
        }
        printf("RESULT death_event_pid: %s latency_us=%.1f\n", match ? "matched" : "not received", match ? (t_event - t_kill) / 1000.0 : -1.0);
        waitpid(child, NULL, 0);
    }

    // 7. Free-memory trigger: units, latency, and whether it fires again after re-crossing.
    {
        drain_pulses();
        const size_t size = 48 * MIB;
        long long start_free = value_of(free_id);
        struct sigevent down_ev, up_ev;
        pulse_event(CODE_FREE_DOWN, &down_ev);
        pulse_event(CODE_FREE_UP, &up_ev);
        uint64_t trigger = (uint64_t)(start_free - (long long)(32 * MIB));
        int down_id = procmgr_value_notify_add(PROCMGR_VALUE_FREE_MEM | PROCMGR_VALUE_TRIGGER_DOWN, 0, trigger, &down_ev);
        printf("RESULT free_trigger_down_register: %s\n", down_id == -1 ? strerror(errno) : "ok");
        struct _pulse p;
        uint64_t t_event = 0;
        int spurious = wait_pulse(CODE_FREE_DOWN, CODE_FREE_UP, 300, &p, NULL) != -1;
        uint64_t t0 = now_ns();
        void *block = map_anon(size);
        uint64_t t1 = now_ns();
        int got = down_id == -1 ? -1 : wait_pulse(CODE_FREE_DOWN, CODE_FREE_DOWN, 1000, &p, &t_event);
        printf("RESULT free_trigger_down_first: %s spurious_before=%s alloc_us=%.1f event_after_alloc_start_us=%.1f event_after_alloc_return_us=%.1f pulse_value=%d\n",
               got != -1 ? "fired" : "not fired", spurious ? "yes" : "no", (t1 - t0) / 1000.0,
               got != -1 ? (t_event - t0) / 1000.0 : -1.0, got != -1 ? ((double)t_event - (double)t1) / 1000.0 : -1.0,
               got != -1 ? p.value.sival_int : 0);
        int up_id = procmgr_value_notify_add(PROCMGR_VALUE_FREE_MEM | PROCMGR_VALUE_TRIGGER_UP, 0,
                                             (uint64_t)(start_free - (long long)(16 * MIB)), &up_ev);
        if (block) munmap(block, size);
        got = up_id == -1 ? -1 : wait_pulse(CODE_FREE_UP, CODE_FREE_UP, 1000, &p, NULL);
        printf("RESULT free_trigger_up_after_release: %s\n", up_id == -1 ? strerror(errno) : got != -1 ? "fired" : "not fired");
        block = map_anon(size);
        got = down_id == -1 ? -1 : wait_pulse(CODE_FREE_DOWN, CODE_FREE_DOWN, 1000, &p, NULL);
        printf("RESULT free_trigger_down_second_crossing: %s\n", got != -1 ? "fired again" : "did not fire again (one-shot)");
        if (block) munmap(block, size);
        if (down_id != -1) procmgr_event_notify_delete(down_id);
        if (up_id != -1) procmgr_event_notify_delete(up_id);
    }

    // 8. Cost of each observation source.
    {
        const int n = 1000;
        uint64_t t0 = now_ns();
        volatile long long sink = 0;
        for (int i = 0; i < n; ++i) sink += value_of(free_id);
        uint64_t t1 = now_ns();
        for (int i = 0; i < n / 10; ++i) sink += sys_pages("pages_free");
        uint64_t t2 = now_ns();
        for (int i = 0; i < n / 10; ++i) sink += self_pages("as_stats.rlimit_data");
        uint64_t t3 = now_ns();
        (void)sink;
        printf("RESULT cost_per_read_us: procmgr_value_current=%.2f proc_vm_stats=%.2f proc_pid_vmstat=%.2f\n",
               (t1 - t0) / 1000.0 / n, (t2 - t1) / 1000.0 / (n / 10), (t3 - t2) / 1000.0 / (n / 10));
    }

    if (create_id != -1) procmgr_event_notify_delete(create_id);
    if (death_id != -1) procmgr_event_notify_delete(death_id);
    if (free_id != -1) procmgr_event_notify_delete(free_id);
    if (self_id != -1) procmgr_event_notify_delete(self_id);
    printf("RESULT done: all memory released\n");
    return 0;
}
