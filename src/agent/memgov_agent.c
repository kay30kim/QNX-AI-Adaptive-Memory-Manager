/*
 * memgov-agent - the target-side gateway between memgov and supervisory controllers (QNX 8.0).
 *
 * memgov (the resource manager) stays the real-time enforcement layer and never talks to a network.
 * memgov-agent runs beside it at a normal priority and does everything that is not time-critical:
 *
 *   evidence     system memory accounting and its residual, shared-memory objects in /dev/shmem and
 *                which processes map them (DCMD_PROC_MAPINFO dev/ino), /proc/<pid>/vmstat, heap
 *                reports from cooperative processes; all bounded and rate-limited
 *   incidents    opened by memgov's own decisions (pressure level, leak freeze, termination, denied
 *                grant, contiguous allocation failure), investigated deterministically
 *                (memgov_invest.h), recorded, fingerprinted and counted for recurrence
 *   knowledge    a CRC-checked, atomically replaced knowledge base on the target's disk: the
 *                validated ruleset memgov loads at start, incident fingerprints, workload profiles,
 *                each learned rule's measured precision. It survives restarts and disconnections.
 *   controllers  one endpoint for supervisory controllers, local or remote: newline-delimited JSON
 *                (docs/protocol.md) on a Unix socket that only root can open. A remote controller
 *                reaches it through SSH (`ssh root@target memgov-agent --link`), so the network
 *                transport is authenticated and encrypted by OpenSSH, not by this program. memgov
 *                arbitrates control itself (fenced lease, DCMD_MEMGOV_LEASE2): the agent only relays.
 *
 * Usage: memgov-agent [-k kb_dir] [-s socket] [-v]       the daemon
 *        memgov-agent --link [-s socket]                 bridge stdin/stdout to the daemon
 *        memgov-agent --probe <name> [glob]              print one evidence probe (tests, operators)
 *        memgov-agent --test-shm <name> <MiB> <hold_s>   create a named shm object, map it for hold_s,
 *                                                        then unmap and close it WITHOUT unlinking
 *                                                        (verifies orphan detection; test use only)
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <devctl.h>
#include <sys/mman.h>
#include <sys/procfs.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>

#include "../memgov/memgov_api.h"
#include "../memgov/memgov_rules.h"
#include "../common/mg_json.h"
#include "../common/mg_util.h"
#include "memgov_invest.h"

#define AGENT_VERSION   "memgov-agent 1"
#define PROTO_VERSION   1
#define MAX_CLIENTS     4
#define IN_LINE_MAX     (64 * 1024)
#define OUTQ_CAP        (1024 * 1024)
#define HIST_N          80              /* samples kept (40 s at 2 Hz) */
#define HIST_PROCS      96
#define MAX_TRACK       256
#define MAX_SHM         128
#define MAX_PENDING     32
#define KB_FP_MAX       64
#define KB_PROF_MAX     64
#define KB_RSTAT_MAX    32
#define KB_INC_MAX      32
#define OUTCOME_WINDOW_MS 30000

static const char *kb_dir = "/data/home/root/memgov/kb";
static const char *sock_path = "/data/home/root/memgov/agent.sock";
static int verbose;
static volatile sig_atomic_t stop_requested;
static char hostname_[64];
static uint64_t out_seq = 1;

static void logv(const char *fmt, ...) {
    if (!verbose) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
}

/* ---------- process view (from memgov samples) ---------- */

typedef struct {
    int pid;
    char name[48];
    int cls, protected_, leak;
    uint64_t priv, cap, reclaimable, granted, start_ns;
    uint64_t named_t;               /* memgov time when the agent first saw this pid with this name; 0 = before the agent */
    int64_t heap_free, heap_arena;  /* last cooperative heap report, -1 none */
    int seen;
} aproc;

static aproc track[MAX_TRACK];
static int ntrack;
static uint64_t last_t, last_total, last_free;
static uint64_t last_priv_total;        /* memgov's private-memory total over every process (0: older memgov) */
static int last_listed, last_procs_total;
static int last_level;
static int have_sample;
static char memgov_cfg_tiers[64];

typedef struct { uint64_t t, free; int n; struct { int pid; uint64_t priv; } p[HIST_PROCS]; } hist_t;
static hist_t hist[HIST_N];
static int hist_head, hist_n;

static aproc *find_track(int pid) {
    for (int i = 0; i < ntrack; ++i) if (track[i].pid == pid) return &track[i];
    return NULL;
}

static int class_of(const char *s) {
    if (!strcmp(s, "critical")) return MG_CRITICAL;
    if (!strcmp(s, "normal")) return MG_NORMAL;
    if (!strcmp(s, "background")) return MG_BACKGROUND;
    return MG_UNMANAGED;
}

static int level_of(const char *s) { return !strcmp(s, "critical") ? MG_CRIT : !strcmp(s, "low") ? MG_LOW : MG_OK; }

/* The oldest kept sample at or after t (or the oldest one). */
static const hist_t *hist_at(uint64_t t) {
    const hist_t *best = NULL;
    for (int k = 0; k < hist_n; ++k) {
        const hist_t *h = &hist[(hist_head - hist_n + k + HIST_N) % HIST_N];
        if (!best) best = h;
        if (h->t >= t) return h;
    }
    return best;
}

static uint64_t hist_priv(const hist_t *h, int pid, uint64_t def) {
    if (!h) return def;
    for (int i = 0; i < h->n; ++i) if (h->p[i].pid == pid) return h->p[i].priv;
    return def;
}

/* ---------- clients ---------- */

typedef struct {
    int fd;
    int hello;
    char controller[32], role[16], session[17];
    int priority;
    int tel;                        /* 0 none, 1 events only, 2 everything */
    uint64_t epoch, nonce;          /* lease token this session holds (stays on the target) */
    int holds;
    long long last_seq;
    struct { long long seq; char *line; } acks[16];
    int ack_next;
    char *inbuf;
    mgu_lines in;
    char *q;
    size_t qlen, qoff;
    unsigned long tel_dropped;
    uint64_t probe_window;
    int probes;
} client_t;

static client_t clients[MAX_CLIENTS];
static int listen_fd = -1;

static void client_reset(client_t *c) {
    for (int k = 0; k < 16; ++k) free(c->acks[k].line);
    free(c->inbuf);
    free(c->q);
    memset(c, 0, sizeof *c);
    c->fd = -1;
}

/* Queues one line for a client. Telemetry is dropped first when the client falls behind; if even an
 * essential message does not fit, the client is not reading and is disconnected. */
static void send_line(client_t *c, const char *line, size_t len, int essential) {
    if (c->fd < 0) return;
    if (!essential && c->qlen - c->qoff + len > OUTQ_CAP * 3 / 4) { c->tel_dropped++; return; }
    if (c->qlen + len + 1 > OUTQ_CAP) {
        memmove(c->q, c->q + c->qoff, c->qlen - c->qoff);
        c->qlen -= c->qoff;
        c->qoff = 0;
    }
    if (c->qlen + len + 1 > OUTQ_CAP) {
        logv("agent: client %s is not reading; disconnecting\n", c->controller);
        shutdown(c->fd, SHUT_RDWR);
        return;
    }
    memcpy(c->q + c->qlen, line, len);
    c->qlen += len;
    if (!len || line[len - 1] != '\n') c->q[c->qlen++] = '\n';
}

static void flush_client(client_t *c) {
    while (c->fd >= 0 && c->qoff < c->qlen) {
        ssize_t w = write(c->fd, c->q + c->qoff, c->qlen - c->qoff);
        if (w <= 0) return;
        c->qoff += (size_t)w;
    }
    if (c->qoff == c->qlen) c->qoff = c->qlen = 0;
}

/* Starts a message with the common envelope. */
static void env(mw_buf *w, char *buf, size_t cap, const char *type) {
    mw_init(w, buf, cap);
    mw(w, "{\"v\":%d,\"type\":\"%s\",\"seq\":%llu,\"t_ns\":%llu", PROTO_VERSION, type, (unsigned long long)out_seq++, (unsigned long long)mgu_now_ns());
}

static void broadcast(const char *line, size_t len, int essential, int min_tel) {
    for (int i = 0; i < MAX_CLIENTS; ++i)
        if (clients[i].fd >= 0 && clients[i].hello && clients[i].tel >= min_tel) send_line(&clients[i], line, len, essential);
}

/* Acknowledgement of one request, cached for duplicate detection. */
static void send_ack(client_t *c, long long re, int code, const char *message, const char *extra) {
    char buf[4096];
    mw_buf w;
    env(&w, buf, sizeof buf, "ack");
    mw(&w, ",\"re\":%lld,\"ok\":%s,\"code\":%d,\"message\":", re, code ? "false" : "true", code);
    mw_str(&w, message ? message : "");
    if (extra) mw(&w, ",%s", extra);
    mw(&w, "}");
    if (w.overflow) { mw_init(&w, buf, sizeof buf); mw(&w, "{\"v\":1,\"type\":\"ack\",\"re\":%lld,\"ok\":false,\"code\":%d,\"message\":\"reply too large\"}", re, E2BIG); }
    send_line(c, buf, w.len, 1);
    int k = c->ack_next++ % 16;
    free(c->acks[k].line);
    c->acks[k].seq = re;
    c->acks[k].line = strdup(buf);
}

static void send_error(client_t *c, long long re, const char *code, const char *message) {
    char buf[512];
    mw_buf w;
    env(&w, buf, sizeof buf, "error");
    mw(&w, ",\"re\":%lld,\"code\":", re);
    mw_str(&w, code);
    mw(&w, ",\"message\":");
    mw_str(&w, message);
    mw(&w, "}");
    send_line(c, buf, w.len, 1);
}

/* ---------- memgov access ---------- */

static int mg_fd = -1;

static int memgov_fd(void) {
    if (mg_fd >= 0) return mg_fd;
    mg_fd = open(MEMGOV_PATH, O_RDWR);
    return mg_fd;
}

static int memgov_devctl(int dcmd, void *data, size_t n) {
    int fd = memgov_fd();
    if (fd < 0) return ENOENT;
    int err = devctl(fd, dcmd, data, n, NULL);
    if (err == EBADF || err == ENOENT || err == ESRCH) { close(mg_fd); mg_fd = -1; }
    return err;
}

/* ---------- evidence ---------- */

typedef struct { uint64_t page_count, allocated, free_, kernel, reserved, cache_shmem; int ok; } vmstats_t;

static vmstats_t read_vmstats(void) {
    vmstats_t v;
    memset(&v, 0, sizeof v);
    char buf[4096];
    long n = mgu_read_file("/proc/vm/stats", buf, sizeof buf);
    if (n <= 0) return v;
    long page = sysconf(_SC_PAGESIZE);
    struct { const char *k; uint64_t *dst; } map[] = { { "page_count=", &v.page_count }, { "pages_allocated=", &v.allocated },
        { "pages_free=", &v.free_ }, { "pages_kernel=", &v.kernel }, { "pages_reserved=", &v.reserved }, { "cache_shmem=", &v.cache_shmem } };
    for (char *line = strtok(buf, "\n"); line; line = strtok(NULL, "\n"))
        for (size_t i = 0; i < sizeof map / sizeof map[0]; ++i)
            if (!strncmp(line, map[i].k, strlen(map[i].k))) *map[i].dst = strtoull(line + strlen(map[i].k), NULL, 0) * (uint64_t)page;
    v.ok = v.page_count != 0;
    return v;
}

/* /dev/shmem holds two kinds of RAM-backed objects: shared-memory objects (shm_open, S_IFNAM) and
 * ordinary files written under /tmp, which is /dev/shmem on these images. Both use RAM; only a shared
 * memory object can be "orphaned" (left behind by a process that never unlinked it). */
typedef struct { char name[64]; uint64_t size; dev_t dev; ino_t ino; int mappers; int is_shm; } shmobj_t;
static shmobj_t shm[MAX_SHM];
static int nshm, shm_truncated;

/* Lists /dev/shmem: named shared-memory objects and their sizes (allocated at ftruncate). */
static uint64_t list_shm(void) {
    nshm = 0;
    shm_truncated = 0;
    uint64_t total = 0;
    DIR *d = opendir("/dev/shmem");
    if (!d) return 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char path[320];
        snprintf(path, sizeof path, "/dev/shmem/%s", e->d_name);
        struct stat sb;
        if (stat(path, &sb) != 0) continue;
        int is_shm = S_TYPEISSHM(&sb);
        if (!is_shm && !S_ISREG(sb.st_mode)) continue;      /* semaphores, message queues, ... */
        total += (uint64_t)sb.st_size;
        if (nshm >= MAX_SHM) { shm_truncated = 1; continue; }
        snprintf(shm[nshm].name, sizeof shm[nshm].name, "%s", e->d_name);
        shm[nshm].size = (uint64_t)sb.st_size;
        shm[nshm].dev = sb.st_dev;
        shm[nshm].ino = sb.st_ino;
        shm[nshm].mappers = 0;
        shm[nshm].is_shm = is_shm;
        nshm++;
    }
    closedir(d);
    return total;
}

/* Which processes map each object: DCMD_PROC_MAPINFO gives every mapping's dev/ino. Every process in
 * /proc is scanned, not only the ones memgov manages: a system process mapping an object must keep
 * it from looking orphaned. Bounded: at most 512 processes and 1024 mappings each. Returns how many
 * processes were scanned; *failed counts the ones that could not be read (their mappings unknown). */
static int scan_mappers_ex(int *failed) {
    static procfs_mapinfo maps[1024];
    int scanned = 0, fails = 0;
    DIR *d = opendir("/proc");
    if (!d) { if (failed) *failed = -1; return 0; }
    struct dirent *e;
    while ((e = readdir(d)) && scanned + fails < 512) {
        char *end;
        long pid = strtol(e->d_name, &end, 10);
        if (*end || pid <= 0) continue;
        char path[64];
        snprintf(path, sizeof path, "/proc/%ld/ctl", pid);
        int fd = open(path, O_RDONLY);
        if (fd == -1) { snprintf(path, sizeof path, "/proc/%ld/as", pid); fd = open(path, O_RDONLY); }
        if (fd == -1) { fails++; continue; }
        int num = 0;
        int err = devctl(fd, DCMD_PROC_MAPINFO, maps, sizeof maps, &num);
        close(fd);
        if (err != EOK) { fails++; continue; }
        scanned++;
        if (num > 1024) num = 1024;
        for (int s = 0; s < nshm; ++s) {
            for (int m = 0; m < num; ++m)
                if (maps[m].ino && maps[m].ino == shm[s].ino && maps[m].dev == shm[s].dev) { shm[s].mappers++; break; }
        }
    }
    closedir(d);
    if (failed) *failed = fails;
    return scanned;
}

static int scan_failed;
static int scan_mappers(void) { return scan_mappers_ex(&scan_failed); }

/* Key=value numbers from /proc/<pid>/vmstat (map_shared, anon, ...). Returns -1 when unreadable. */
static int64_t vmstat_field(int pid, const char *key) {
    char path[64], buf[2048];
    snprintf(path, sizeof path, "/proc/%d/vmstat", pid);
    long n = mgu_read_file(path, buf, sizeof buf);
    if (n <= 0) return -1;
    size_t kl = strlen(key);
    for (char *line = strtok(buf, "\n"); line; line = strtok(NULL, "\n")) {
        while (*line == ' ') line++;
        if (!strncmp(line, key, kl) && line[kl] == '=') return (int64_t)strtoull(line + kl + 1, NULL, 0);
    }
    return -1;
}

typedef struct { uint64_t t; vmstats_t vm; uint64_t priv_sum, shm_total; int64_t residual; } acct_t;
static acct_t acct_ring[16];
static int acct_n, acct_head;
static int64_t residual_base = -1;      /* EWMA of the residual while the level is OK */

static acct_t take_accounting(void) {
    acct_t a;
    memset(&a, 0, sizeof a);
    a.t = last_t;
    a.vm = read_vmstats();
    /* memgov's own total covers every process, also those its sample left out when it was full */
    if (last_priv_total) a.priv_sum = last_priv_total;
    else for (int i = 0; i < ntrack; ++i) a.priv_sum += track[i].priv;
    a.shm_total = list_shm();
    /* allocated RAM at the same memgov tick as the private total: page_count - free(sample) - kernel -
     * reserved (the identity verified on the target), so a fast burst does not show up as residual */
    uint64_t alloc = a.vm.allocated;
    if (a.vm.ok && last_free && a.vm.page_count > last_free + a.vm.kernel + a.vm.reserved) alloc = a.vm.page_count - last_free - a.vm.kernel - a.vm.reserved;
    a.residual = a.vm.ok ? (int64_t)alloc - (int64_t)a.priv_sum - (int64_t)a.shm_total : -1;
    return a;
}

static void record_accounting(void) {
    acct_t a = take_accounting();
    acct_ring[acct_head] = a;
    acct_head = (acct_head + 1) % 16;
    if (acct_n < 16) acct_n++;
    if (a.residual >= 0 && last_level == MG_OK)
        residual_base = residual_base < 0 ? a.residual : (residual_base * 7 + a.residual) / 8;
}

static const acct_t *acct_before(uint64_t t) {
    const acct_t *best = NULL;
    for (int k = 0; k < acct_n; ++k) {
        const acct_t *a = &acct_ring[(acct_head - 1 - k + 16) % 16];
        if (a->t <= t) return a;
        best = a;
    }
    return best;
}

/* ---------- knowledge base (target disk) ---------- */

typedef struct { char fp[128]; int cause; uint32_t count, last_conf; char first[24], last[24]; } kb_fp_t;
typedef struct { char name[48]; uint64_t peak, max_rise_bps, asked, credited; uint32_t obs, reclaims; } kb_prof_t;
typedef struct { char id[24]; uint32_t version, tp, fa, during, act_fires, act_followed, act_quiet; uint64_t lead_ms_sum; } kb_rstat_t;

static kb_fp_t kb_fp[KB_FP_MAX];
static int kb_nfp;
static kb_prof_t kb_prof[KB_PROF_MAX];
static int kb_nprof;
static kb_rstat_t kb_rs[KB_RSTAT_MAX];
static int kb_nrs;
static char *kb_inc[KB_INC_MAX];
static int kb_ninc, kb_inc_head;
static uint64_t incident_seq;
static int kb_dirty;
static uint64_t kb_saved_ms;
static mgr_set kb_rules;                /* the validated ruleset as persisted (memgov loads it at start) */

static void kb_path(char *out, size_t n, const char *file) { snprintf(out, n, "%s/%s", kb_dir, file); }

static kb_fp_t *kb_fp_get(const char *fp, int create) {
    for (int i = 0; i < kb_nfp; ++i) if (!strcmp(kb_fp[i].fp, fp)) return &kb_fp[i];
    if (!create) return NULL;
    int slot = kb_nfp < KB_FP_MAX ? kb_nfp++ : 0;
    if (slot == 0 && kb_nfp == KB_FP_MAX) {             /* full: replace the least recurrent */
        for (int i = 1; i < kb_nfp; ++i) if (kb_fp[i].count < kb_fp[slot].count) slot = i;
    }
    memset(&kb_fp[slot], 0, sizeof kb_fp[slot]);
    snprintf(kb_fp[slot].fp, sizeof kb_fp[slot].fp, "%s", fp);
    return &kb_fp[slot];
}

static kb_prof_t *kb_prof_get(const char *name, int create) {
    for (int i = 0; i < kb_nprof; ++i) if (!strcmp(kb_prof[i].name, name)) return &kb_prof[i];
    if (!create) return NULL;
    int slot = kb_nprof < KB_PROF_MAX ? kb_nprof++ : -1;
    if (slot < 0) { slot = 0; for (int i = 1; i < kb_nprof; ++i) if (kb_prof[i].obs < kb_prof[slot].obs) slot = i; }
    memset(&kb_prof[slot], 0, sizeof kb_prof[slot]);
    snprintf(kb_prof[slot].name, sizeof kb_prof[slot].name, "%s", name);
    return &kb_prof[slot];
}

static kb_rstat_t *kb_rstat_get(const char *id, uint32_t version) {
    for (int i = 0; i < kb_nrs; ++i) if (!strcmp(kb_rs[i].id, id) && kb_rs[i].version == version) return &kb_rs[i];
    int slot = kb_nrs < KB_RSTAT_MAX ? kb_nrs++ : (int)(out_seq % KB_RSTAT_MAX);
    memset(&kb_rs[slot], 0, sizeof kb_rs[slot]);
    snprintf(kb_rs[slot].id, sizeof kb_rs[slot].id, "%s", id);
    kb_rs[slot].version = version;
    return &kb_rs[slot];
}

static void kb_save(void) {
    static char buf[128 * 1024];
    char path[300];
    mw_buf w;
    mw_init(&w, buf, sizeof buf - 32);
    mw(&w, "memgov-kb fingerprints 1\n");
    for (int i = 0; i < kb_nfp; ++i)
        mw(&w, "%s\t%d\t%u\t%u\t%s\t%s\n", kb_fp[i].fp, kb_fp[i].cause, kb_fp[i].count, kb_fp[i].last_conf, kb_fp[i].first, kb_fp[i].last);
    kb_path(path, sizeof path, "fingerprints.kb");
    if (!w.overflow) mgu_kb_write(path, buf, w.len, sizeof buf);
    mw_init(&w, buf, sizeof buf - 32);
    mw(&w, "memgov-kb profiles 1\n");
    for (int i = 0; i < kb_nprof; ++i)
        mw(&w, "%s\t%llu\t%llu\t%u\t%llu\t%llu\t%u\n", kb_prof[i].name, (unsigned long long)kb_prof[i].peak, (unsigned long long)kb_prof[i].max_rise_bps,
           kb_prof[i].obs, (unsigned long long)kb_prof[i].asked, (unsigned long long)kb_prof[i].credited, kb_prof[i].reclaims);
    kb_path(path, sizeof path, "profiles.kb");
    if (!w.overflow) mgu_kb_write(path, buf, w.len, sizeof buf);
    mw_init(&w, buf, sizeof buf - 32);
    mw(&w, "memgov-kb rulestats 1\n");
    for (int i = 0; i < kb_nrs; ++i)
        mw(&w, "%s\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%llu\n", kb_rs[i].id, kb_rs[i].version, kb_rs[i].tp, kb_rs[i].fa, kb_rs[i].during, kb_rs[i].act_fires,
           kb_rs[i].act_followed, kb_rs[i].act_quiet, (unsigned long long)kb_rs[i].lead_ms_sum);
    kb_path(path, sizeof path, "rulestats.kb");
    if (!w.overflow) mgu_kb_write(path, buf, w.len, sizeof buf);
    mw_init(&w, buf, sizeof buf - 32);
    mw(&w, "memgov-kb incidents 1\nnext\t%llu\n", (unsigned long long)incident_seq);
    for (int k = 0; k < kb_ninc; ++k) {
        const char *line = kb_inc[(kb_inc_head - kb_ninc + k + KB_INC_MAX) % KB_INC_MAX];
        if (line) mw(&w, "%s\n", line);
    }
    kb_path(path, sizeof path, "incidents.kb");
    if (!w.overflow) mgu_kb_write(path, buf, w.len, sizeof buf);
    kb_dirty = 0;
    kb_saved_ms = mgu_now_ms();
}

static void kb_add_incident(const char *json) {
    int k = kb_inc_head;
    free(kb_inc[k]);
    kb_inc[k] = strdup(json);
    kb_inc_head = (kb_inc_head + 1) % KB_INC_MAX;
    if (kb_ninc < KB_INC_MAX) kb_ninc++;
}

static void kb_load(void) {
    static char buf[128 * 1024];
    char path[300];
    int corrupt = 0;
    kb_path(path, sizeof path, "fingerprints.kb");
    long n = mgu_kb_read(path, buf, sizeof buf);
    if (n == -2) corrupt++;
    if (n > 0) {
        for (char *line = strtok(buf, "\n"); line; line = strtok(NULL, "\n")) {
            if (!strncmp(line, "memgov-kb", 9) || kb_nfp >= KB_FP_MAX) continue;
            kb_fp_t f;
            memset(&f, 0, sizeof f);
            if (sscanf(line, "%127[^\t]\t%d\t%u\t%u\t%23[^\t]\t%23s", f.fp, &f.cause, &f.count, &f.last_conf, f.first, f.last) >= 4) kb_fp[kb_nfp++] = f;
        }
    }
    kb_path(path, sizeof path, "profiles.kb");
    n = mgu_kb_read(path, buf, sizeof buf);
    if (n == -2) corrupt++;
    if (n > 0) {
        for (char *line = strtok(buf, "\n"); line; line = strtok(NULL, "\n")) {
            if (!strncmp(line, "memgov-kb", 9) || kb_nprof >= KB_PROF_MAX) continue;
            kb_prof_t p;
            unsigned long long a, b, c, d;
            memset(&p, 0, sizeof p);
            if (sscanf(line, "%47[^\t]\t%llu\t%llu\t%u\t%llu\t%llu\t%u", p.name, &a, &b, &p.obs, &c, &d, &p.reclaims) == 7) {
                p.peak = a; p.max_rise_bps = b; p.asked = c; p.credited = d;
                kb_prof[kb_nprof++] = p;
            }
        }
    }
    kb_path(path, sizeof path, "rulestats.kb");
    n = mgu_kb_read(path, buf, sizeof buf);
    if (n == -2) corrupt++;
    if (n > 0) {
        for (char *line = strtok(buf, "\n"); line; line = strtok(NULL, "\n")) {
            if (!strncmp(line, "memgov-kb", 9) || kb_nrs >= KB_RSTAT_MAX) continue;
            kb_rstat_t r;
            unsigned long long lead;
            memset(&r, 0, sizeof r);
            if (sscanf(line, "%23[^\t]\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%llu", r.id, &r.version, &r.tp, &r.fa, &r.during, &r.act_fires, &r.act_followed, &r.act_quiet, &lead) == 9) {
                r.lead_ms_sum = lead;
                kb_rs[kb_nrs++] = r;
            }
        }
    }
    kb_path(path, sizeof path, "incidents.kb");
    n = mgu_kb_read(path, buf, sizeof buf);
    if (n == -2) corrupt++;
    if (n > 0) {
        char *save = NULL;
        for (char *line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
            if (!strncmp(line, "memgov-kb", 9)) continue;
            if (!strncmp(line, "next\t", 5)) { incident_seq = strtoull(line + 5, NULL, 10); continue; }
            if (line[0] == '{') kb_add_incident(line);
        }
    }
    static char rtext[MGR_TEXT_MAX + 2];
    kb_path(path, sizeof path, "ruleset.mgr");
    n = mgu_read_file(path, rtext, sizeof rtext);
    char err[160];
    if (n > 0 && !mgr_parse_set(&kb_rules, rtext, 1, err, sizeof err)) { corrupt++; mgr_set_init(&kb_rules); }
    if (corrupt) fprintf(stderr, "memgov-agent: %d knowledge file(s) failed their CRC check and were ignored\n", corrupt);
    logv("agent: knowledge loaded: %d fingerprints, %d profiles, %d rule stats, %d incidents, ruleset v%u (%d rules)\n", kb_nfp, kb_nprof, kb_nrs, kb_ninc,
         kb_rules.version, kb_rules.nrules);
}

static int persist_ruleset(const mgr_set *s) {
    static char text[MGR_TEXT_MAX + 64];
    size_t n = mgr_format_set(s, text, sizeof text);
    if (!n) return -1;
    char path[300];
    kb_path(path, sizeof path, "ruleset.mgr");
    return mgu_write_atomic(path, text, n);
}

/* ---------- rule outcomes (measured precision of learned rules, on the target) ---------- */

typedef struct { char id[24]; uint32_t version; int active; uint64_t t; int used; } pending_t;
static pending_t pending[MAX_PENDING];

static void outcome_msg(const pending_t *p, const char *outcome, uint64_t lead_ms) {
    char buf[512];
    mw_buf w;
    env(&w, buf, sizeof buf, "rule_outcome");
    mw(&w, ",\"rule\":");
    mw_str(&w, p->id);
    mw(&w, ",\"version\":%u,\"mode\":\"%s\",\"outcome\":\"%s\",\"lead_ms\":%llu}", p->version, p->active ? "active" : "shadow", outcome, (unsigned long long)lead_ms);
    broadcast(buf, w.len, 1, 0);
}

static void outcome_fire(const char *id, uint32_t version, int active, uint64_t t, int during_incident) {
    kb_rstat_t *r = kb_rstat_get(id, version);
    if (active) r->act_fires++;
    if (during_incident) {
        if (!active) r->during++;
        pending_t p = { .version = version, .active = active, .t = t };
        snprintf(p.id, sizeof p.id, "%s", id);
        outcome_msg(&p, "during_incident", 0);
        kb_dirty = 1;
        return;
    }
    for (int i = 0; i < MAX_PENDING; ++i) {
        if (pending[i].used) continue;
        pending[i].used = 1;
        snprintf(pending[i].id, sizeof pending[i].id, "%s", id);
        pending[i].version = version;
        pending[i].active = active;
        pending[i].t = t;
        return;
    }
}

static void outcome_incident(uint64_t t_open) {
    for (int i = 0; i < MAX_PENDING; ++i) {
        pending_t *p = &pending[i];
        if (!p->used || p->t > t_open || t_open - p->t > (uint64_t)OUTCOME_WINDOW_MS * 1000000ull) continue;
        kb_rstat_t *r = kb_rstat_get(p->id, p->version);
        uint64_t lead = (t_open - p->t) / 1000000ull;
        if (p->active) r->act_followed++; else { r->tp++; r->lead_ms_sum += lead; }
        outcome_msg(p, "incident_followed", lead);
        p->used = 0;
        kb_dirty = 1;
    }
}

static void outcome_tick(uint64_t now_t) {
    for (int i = 0; i < MAX_PENDING; ++i) {
        pending_t *p = &pending[i];
        if (!p->used || now_t < p->t || now_t - p->t <= (uint64_t)OUTCOME_WINDOW_MS * 1000000ull) continue;
        kb_rstat_t *r = kb_rstat_get(p->id, p->version);
        if (p->active) r->act_quiet++; else r->fa++;
        outcome_msg(p, "no_incident", 0);
        p->used = 0;
        kb_dirty = 1;
    }
}

/* ---------- incidents ---------- */

typedef struct {
    int open;
    uint64_t id;
    int trigger;
    uint64_t t_open, t_last_trigger, t_ok_since, t_free_min;
    int peak_level;
    uint64_t free_before, free_min;
    uint64_t time_low_ns, time_crit_ns, last_sample_t;
    int decisions, caps, terms, denied, contig;
    int priv_n, before_n;
    aproc at_min[HIST_PROCS];       /* every process as it was at the worst point (it may exit before the close) */
    struct { int pid; uint64_t priv; } before[HIST_PROCS];   /* 10 s before the incident opened */
    int64_t shm_before, shm_at_open, orphan_bytes;
    int orphan_count, scanned;
    char orphan_name[MGI_NAME];
    int64_t residual_at_open;
    char rules_before[512];
    vmstats_t vm_open;
    double evidence_ms, investigate_ms;   /* measured cost of the evidence taken at the trigger, and of the investigation */
} incident_t;

static incident_t inc;

static const char *trigger_kind(int t) { return mgi_trigger_names[t]; }

static void incident_snapshot_min(void) {
    inc.priv_n = 0;
    for (int i = 0; i < ntrack && inc.priv_n < HIST_PROCS; ++i) inc.at_min[inc.priv_n++] = track[i];
}

static void incident_open(int trigger, uint64_t t) {
    if (inc.open) {
        inc.t_last_trigger = t;
        if (trigger == MGI_T_CRITICAL && inc.trigger == MGI_T_LOW) inc.trigger = MGI_T_CRITICAL;
        return;
    }
    memset(&inc, 0, sizeof inc);
    inc.open = 1;
    inc.id = ++incident_seq;
    inc.trigger = trigger;
    inc.t_open = inc.t_last_trigger = t;
    inc.peak_level = last_level;
    const hist_t *h = hist_at(t > 10000000000ull ? t - 10000000000ull : 0);
    inc.free_before = h ? h->free : last_free;
    inc.free_min = last_free;
    inc.t_free_min = t;
    inc.last_sample_t = t;
    /* the "before" picture is taken now: the history ring may have moved on by the close */
    for (int k = 0; h && k < h->n && inc.before_n < HIST_PROCS; ++k) { inc.before[inc.before_n].pid = h->p[k].pid; inc.before[inc.before_n].priv = h->p[k].priv; inc.before_n++; }
    incident_snapshot_min();
    /* Bounded evidence at the trigger: accounting + /dev/shmem + mapping owners (a few ms). */
    uint64_t c0 = mgu_now_ns();
    acct_t a = take_accounting();
    inc.vm_open = a.vm;
    inc.shm_at_open = (int64_t)a.shm_total;
    inc.residual_at_open = a.residual;
    const acct_t *b = acct_before(t > 10000000000ull ? t - 10000000000ull : 0);
    inc.shm_before = b ? (int64_t)b->shm_total : -1;
    inc.orphan_bytes = -1;
    if (nshm) {
        inc.scanned = scan_mappers();
        inc.orphan_bytes = 0;
        uint64_t biggest = 0;
        for (int s = 0; s < nshm; ++s) {
            if (!shm[s].is_shm || shm[s].mappers || shm[s].size < 1024 * 1024) continue;
            inc.orphan_bytes += (int64_t)shm[s].size;
            inc.orphan_count++;
            if (shm[s].size > biggest) { biggest = shm[s].size; snprintf(inc.orphan_name, sizeof inc.orphan_name, "%s", shm[s].name); }
        }
    }
    /* learned rules that fired in the minute before (anticipation evidence) */
    mw_buf w;
    mw_init(&w, inc.rules_before, sizeof inc.rules_before);
    mw(&w, "[");
    int first = 1;
    for (int i = 0; i < MAX_PENDING; ++i) {
        if (!pending[i].used || pending[i].t > t || t - pending[i].t > 60000000000ull) continue;
        mw(&w, "%s{\"rule\":", first ? "" : ",");
        mw_str(&w, pending[i].id);
        mw(&w, ",\"mode\":\"%s\",\"lead_ms\":%llu}", pending[i].active ? "active" : "shadow", (unsigned long long)((t - pending[i].t) / 1000000ull));
        first = 0;
    }
    mw(&w, "]");
    if (w.overflow) snprintf(inc.rules_before, sizeof inc.rules_before, "[]");
    inc.evidence_ms = (double)(mgu_now_ns() - c0) / 1e6;
    outcome_incident(t);
    char buf[1024];
    env(&w, buf, sizeof buf, "incident");
    mw(&w, ",\"phase\":\"open\",\"incident\":{\"id\":%llu,\"trigger\":\"%s\",\"t_open\":%llu,\"free\":%llu,\"level\":\"%s\",\"evidence_ms\":%.3f,"
           "\"shm_bytes\":%lld,\"orphan_bytes\":%lld,\"rules_before\":%s}}",
       (unsigned long long)inc.id, trigger_kind(trigger), (unsigned long long)t, (unsigned long long)last_free, mg_level_names[last_level],
       (double)(mgu_now_ns() - c0) / 1e6, (long long)inc.shm_at_open, (long long)inc.orphan_bytes, inc.rules_before);
    broadcast(buf, w.len, 1, 0);
}

static void incident_close(uint64_t t) {
    mgi_input in;
    memset(&in, 0, sizeof in);
    in.trigger = inc.trigger;
    in.total = last_total;
    in.free_before = inc.free_before;
    in.free_min = inc.free_min;
    in.window_ms = 10000 + (inc.t_free_min - inc.t_open) / 1000000ull;
    for (int k = 0; k < inc.priv_n && in.nprocs < MGI_MAX_PROCS; ++k) {
        const aproc *a = &inc.at_min[k];
        mgi_proc *p = &in.p[in.nprocs];
        memset(p, 0, sizeof *p);
        p->pid = a->pid;
        snprintf(p->name, sizeof p->name, "%s", a->name);
        p->cls = a->cls;
        p->protected_ = a->protected_;
        p->priv_now = a->priv;
        /* not running 10 s before the incident: all of it is growth (no history at all: no growth known) */
        p->priv_before = inc.before_n ? 0 : a->priv;
        for (int j = 0; j < inc.before_n; ++j) if (inc.before[j].pid == a->pid) { p->priv_before = inc.before[j].priv; break; }
        p->age_ms = a->named_t && inc.t_free_min >= a->named_t ? (inc.t_free_min - a->named_t) / 1000000ull : UINT64_MAX;
        p->map_shared = -1;
        p->heap_free = a->heap_free;
        p->heap_arena = a->heap_arena;
        p->reclaimable = a->reclaimable;
        p->leak_capped = a->leak;
        in.nprocs++;
    }
    in.shm_now = inc.shm_at_open;
    in.shm_before = inc.shm_before;
    in.orphan_bytes = inc.orphan_bytes;
    in.orphan_count = inc.orphan_count;
    snprintf(in.orphan_name, sizeof in.orphan_name, "%s", inc.orphan_name);
    in.residual_now = inc.residual_at_open;
    in.residual_base = residual_base;
    in.contig_failures = inc.contig;
    mgi_finding f;
    uint64_t c_inv = mgu_now_ns();
    mgi_investigate(&in, &f);
    inc.investigate_ms = (double)(mgu_now_ns() - c_inv) / 1e6;
    kb_fp_t *fp = kb_fp_get(f.fingerprint, 1);
    int seen_before = (int)fp->count;
    fp->count++;
    fp->cause = f.cause;
    fp->last_conf = (uint32_t)f.confidence;
    char wall[24];
    mgu_wall_iso(wall, sizeof wall);
    if (!fp->first[0]) snprintf(fp->first, sizeof fp->first, "%s", wall);
    snprintf(fp->last, sizeof fp->last, "%s", wall);
    int novel = !seen_before || f.cause == MGI_UNKNOWN || f.cause == MGI_UNATTRIBUTED || f.confidence < 50;
    /* the incident record: what happened, what memgov did, the finding and its evidence */
    static char rec[8192];
    mw_buf w;
    mw_init(&w, rec, sizeof rec);
    mw(&w, "{\"id\":%llu,\"wall\":\"%s\",\"trigger\":\"%s\",\"t_open\":%llu,\"t_close\":%llu,\"duration_ms\":%llu,\"peak_level\":\"%s\","
           "\"time_low_ms\":%llu,\"time_critical_ms\":%llu,\"free_before\":%llu,\"free_min\":%llu,\"total\":%llu,"
           "\"decisions\":%d,\"caps\":%d,\"terminations\":%d,\"grants_denied\":%d,\"evidence_ms\":%.3f,\"investigate_ms\":%.3f,\"rules_before\":%s,",
       (unsigned long long)inc.id, wall, trigger_kind(inc.trigger), (unsigned long long)inc.t_open, (unsigned long long)t,
       (unsigned long long)((t - inc.t_open) / 1000000ull), mg_level_names[inc.peak_level], (unsigned long long)(inc.time_low_ns / 1000000ull),
       (unsigned long long)(inc.time_crit_ns / 1000000ull), (unsigned long long)inc.free_before, (unsigned long long)inc.free_min, (unsigned long long)last_total,
       inc.decisions, inc.caps, inc.terms, inc.denied, inc.evidence_ms, inc.investigate_ms, inc.rules_before);
    mw(&w, "\"finding\":{\"cause\":\"%s\",\"confidence\":%d,\"fingerprint\":", mgi_cause_names[f.cause], f.confidence);
    mw_str(&w, f.fingerprint);
    mw(&w, ",\"recurrence\":%d,\"novel\":%s,\"summary\":", seen_before + 1, novel ? "true" : "false");
    mw_str(&w, f.summary);
    mw(&w, ",\"demand\":%llu,\"explained\":%llu,\"unexplained\":%lld,\"suspects\":[", (unsigned long long)f.demand, (unsigned long long)f.explained,
       (long long)f.unexplained);
    for (int k = 0; k < f.nsuspects; ++k) { if (k) mw(&w, ","); mw_str(&w, f.suspects[k]); }
    mw(&w, "],\"alternatives\":[");
    for (int k = 0; k < f.nalt; ++k) mw(&w, "%s\"%s\"", k ? "," : "", mgi_cause_names[f.alt[k]]);
    mw(&w, "],\"evidence\":{");
    for (int k = 0; k < f.nev; ++k) mw(&w, "%s\"%s\":%lld", k ? "," : "", f.ev[k].key, (long long)f.ev[k].value);
    mw(&w, "}},\"processes\":[");
    /* the growers, with what the miner and an AI model need: age, growth, donors */
    int first = 1;
    for (int k = 0; k < in.nprocs; ++k) {
        const mgi_proc *p = &in.p[k];
        int64_t g = mgi_growth(p);
        if (g < (int64_t)(4 * MGI_MIB) && !p->reclaimable) continue;
        mw(&w, "%s{\"name\":", first ? "" : ",");
        mw_str(&w, p->name);
        mw(&w, ",\"pid\":%d,\"class\":\"%s\",\"before\":%llu,\"at_min\":%llu,\"growth\":%lld,\"age_ms\":%lld,\"reclaimable\":%llu}", p->pid,
           mg_class_names[p->cls < 0 || p->cls > 3 ? 3 : p->cls], (unsigned long long)p->priv_before, (unsigned long long)p->priv_now, (long long)g,
           p->age_ms == UINT64_MAX ? -1ll : (long long)p->age_ms, (unsigned long long)p->reclaimable);
        first = 0;
        if (w.len > sizeof rec - 1600) break;
    }
    mw(&w, "],\"accounting\":{\"allocated\":%llu,\"kernel\":%llu,\"shm_objects\":%lld,\"shm_before\":%lld,\"orphans\":%d,\"orphan_bytes\":%lld,"
           "\"mapping_scan_processes\":%d,\"residual\":%lld,\"residual_base\":%lld}}",
       (unsigned long long)inc.vm_open.allocated, (unsigned long long)inc.vm_open.kernel, (long long)inc.shm_at_open, (long long)inc.shm_before, inc.orphan_count,
       (long long)inc.orphan_bytes, inc.scanned, (long long)inc.residual_at_open, (long long)residual_base);
    if (w.overflow) {
        mw_init(&w, rec, sizeof rec);
        mw(&w, "{\"id\":%llu,\"trigger\":\"%s\",\"finding\":{\"cause\":\"%s\",\"fingerprint\":", (unsigned long long)inc.id, trigger_kind(inc.trigger), mgi_cause_names[f.cause]);
        mw_str(&w, f.fingerprint);
        mw(&w, ",\"recurrence\":%d,\"novel\":%s},\"truncated\":true}", seen_before + 1, novel ? "true" : "false");
    }
    kb_add_incident(rec);
    kb_dirty = 1;
    static char msg[8400];
    mw_buf m;
    env(&m, msg, sizeof msg, "incident");
    mw(&m, ",\"phase\":\"close\",\"incident\":");
    mw_raw(&m, rec, w.len);
    mw(&m, "}");
    if (!m.overflow) broadcast(msg, m.len, 1, 0);
    logv("agent: incident %llu closed: %s (%d%%) %s\n", (unsigned long long)inc.id, mgi_cause_names[f.cause], f.confidence, f.summary);
    inc.open = 0;
    kb_save();
}

/* ---------- memgov records ---------- */

static mj_tok toks[4096];
static int memgov_seen_start;

static void on_sample(const mj_doc *d) {
    uint64_t t = (uint64_t)mj_u64(d, mj_get(d, 0, "t_ns"), 0);
    char lv[16];
    mj_str(d, mj_get(d, 0, "level"), lv, sizeof lv);
    int level = level_of(lv);
    last_total = (uint64_t)mj_u64(d, mj_get(d, 0, "total"), last_total);
    last_free = (uint64_t)mj_u64(d, mj_get(d, 0, "free"), last_free);
    last_priv_total = (uint64_t)mj_u64(d, mj_get(d, 0, "private_total"), 0);
    last_procs_total = (int)mj_int(d, mj_get(d, 0, "procs_total"), 0);
    last_listed = (int)mj_int(d, mj_get(d, 0, "procs_listed"), 0);
    uint64_t dt = have_sample && t > last_t ? t - last_t : 0;
    if (inc.open) {
        if (last_level == MG_LOW) inc.time_low_ns += dt;
        if (last_level == MG_CRIT) inc.time_crit_ns += dt;
        if (level > inc.peak_level) inc.peak_level = level;
    }
    last_t = t;
    last_level = level;
    have_sample = 1;
    for (int i = 0; i < ntrack; ++i) track[i].seen = 0;
    int arr = mj_get(d, 0, "procs");
    hist_t *h = &hist[hist_head];
    h->t = t;
    h->free = last_free;
    h->n = 0;
    for (int k = 0, el = arr >= 0 ? arr + 1 : -1; arr >= 0 && k < d->t[arr].size; ++k, el = mj_skip(d, el)) {
        int pid = (int)mj_int(d, mj_get(d, el, "pid"), 0);
        if (pid <= 0) continue;
        char name[48], cls[16];
        mj_str(d, mj_get(d, el, "name"), name, sizeof name);
        mj_str(d, mj_get(d, el, "class"), cls, sizeof cls);
        aproc *a = find_track(pid);
        if (!a || strcmp(a->name, name) != 0) {
            if (!a) {
                if (ntrack >= MAX_TRACK) continue;
                a = &track[ntrack++];
                memset(a, 0, sizeof *a);
                a->heap_free = a->heap_arena = -1;
                a->named_t = memgov_seen_start ? t : 0;   /* present before the agent started: age unknown */
            } else a->named_t = t;                        /* exec: a new program in the same pid */
            a->pid = pid;
            snprintf(a->name, sizeof a->name, "%s", name);
        }
        a->seen = 1;
        uint64_t prev = a->priv;
        a->cls = class_of(cls);
        a->protected_ = (int)mj_int(d, mj_get(d, el, "protected"), 0);
        a->leak = (int)mj_int(d, mj_get(d, el, "leak"), 0);
        a->priv = (uint64_t)mj_u64(d, mj_get(d, el, "private"), 0);
        a->cap = (uint64_t)mj_u64(d, mj_get(d, el, "cap"), 0);
        a->reclaimable = (uint64_t)mj_u64(d, mj_get(d, el, "reclaimable"), 0);
        a->granted = (uint64_t)mj_u64(d, mj_get(d, el, "granted"), 0);
        a->start_ns = (uint64_t)mj_u64(d, mj_get(d, el, "start_ns"), 0);
        if (h->n < HIST_PROCS) { h->p[h->n].pid = pid; h->p[h->n].priv = a->priv; h->n++; }
        /* workload profiles: peak and fastest rise per program (managed ones) */
        if (!a->protected_ && a->cls != MG_UNMANAGED) {
            kb_prof_t *pf = kb_prof_get(name, 1);
            pf->obs++;
            if (a->priv > pf->peak) { pf->peak = a->priv; kb_dirty = 1; }
            if (dt && a->priv > prev && prev) {
                uint64_t rate = (a->priv - prev) * 1000000000ull / dt;
                if (rate > pf->max_rise_bps) pf->max_rise_bps = rate;
            }
        }
    }
    for (int i = 0; i < ntrack; ) {                      /* processes gone from the sample */
        if (!track[i].seen) { track[i] = track[--ntrack]; continue; }
        ++i;
    }
    hist_head = (hist_head + 1) % HIST_N;
    if (hist_n < HIST_N) hist_n++;
    memgov_seen_start = 1;
    int r = mj_get(d, 0, "control");
    (void)r;
    if (inc.open) {
        if (last_free < inc.free_min) { inc.free_min = last_free; inc.t_free_min = t; incident_snapshot_min(); }
        if (level == MG_OK) { if (!inc.t_ok_since) inc.t_ok_since = t; } else inc.t_ok_since = 0;
        uint64_t quiet = 5000000000ull;
        int ok_long = inc.t_ok_since && t - inc.t_ok_since >= quiet && t - inc.t_last_trigger >= quiet;
        if (ok_long || t - inc.t_open > 120000000000ull) incident_close(t);
    }
    outcome_tick(t);
}

static void on_record(const char *line, size_t len) {
    mj_doc d;
    if (mj_parse(&d, line, len, toks, (int)(sizeof toks / sizeof toks[0])) < 0) return;
    char type[16];
    mj_str(&d, mj_get(&d, 0, "type"), type, sizeof type);
    int is_sample = !strcmp(type, "sample");
    /* forward to controllers: everything to tel=2, events/decisions to tel>=1 */
    {
        static char buf[8400];
        mw_buf w;
        mw_init(&w, buf, sizeof buf);
        mw(&w, "{\"v\":%d,\"type\":\"tel\",\"seq\":%llu,\"rec\":", PROTO_VERSION, (unsigned long long)out_seq++);
        mw_raw(&w, line, len);
        mw(&w, "}");
        if (!w.overflow) broadcast(buf, w.len, 0, is_sample ? 2 : 1);
    }
    if (is_sample) { on_sample(&d); return; }
    uint64_t t = (uint64_t)mj_u64(&d, mj_get(&d, 0, "t_ns"), last_t);
    char kind[32];
    if (!strcmp(type, "decision")) {
        char action[16], nw[16], reason[48];
        mj_str(&d, mj_get(&d, 0, "action"), action, sizeof action);
        int applied = mj_bool(&d, mj_get(&d, 0, "applied"), 0);
        if (inc.open && applied) inc.decisions++;
        if (!strcmp(action, "level")) {
            mj_str(&d, mj_get(&d, 0, "new"), nw, sizeof nw);
            int lv = level_of(nw);
            if (lv == MG_LOW) incident_open(MGI_T_LOW, t);
            else if (lv == MG_CRIT) incident_open(MGI_T_CRITICAL, t);
        } else if (!strcmp(action, "cap") && applied) {
            mj_str(&d, mj_get(&d, 0, "reason"), reason, sizeof reason);
            if (!strncmp(reason, "leak:", 5)) incident_open(MGI_T_LEAK, t);
            if (inc.open) inc.caps++;
        } else if (!strcmp(action, "terminate") && applied) {
            incident_open(MGI_T_TERMINATE, t);
            inc.terms++;
        }
        return;
    }
    if (strcmp(type, "event") != 0) return;
    mj_str(&d, mj_get(&d, 0, "kind"), kind, sizeof kind);
    if (!strcmp(kind, "grant_denied")) { incident_open(MGI_T_GRANT_DENIED, t); inc.denied++; }
    else if (!strcmp(kind, "contig_alloc_fail")) { incident_open(MGI_T_CONTIG, t); inc.contig++; }
    else if (!strcmp(kind, "rule_fired") || !strcmp(kind, "rule_would_fire")) {
        char id[24];
        mj_str(&d, mj_get(&d, 0, "rule"), id, sizeof id);
        uint32_t ver = (uint32_t)mj_int(&d, mj_get(&d, 0, "version"), 0);
        outcome_fire(id, ver, kind[5] == 'f', t, inc.open);
    } else if (!strcmp(kind, "rule_demoted")) {
        /* memgov demoted a rule at runtime: persist it as shadow so a restart does not re-activate it */
        char id[24];
        mj_str(&d, mj_get(&d, 0, "rule"), id, sizeof id);
        for (int i = 0; i < kb_rules.nrules; ++i)
            if (!strcmp(kb_rules.r[i].id, id) && kb_rules.r[i].mode == MGR_ACTIVE) { kb_rules.r[i].mode = MGR_SHADOW; persist_ruleset(&kb_rules); }
    } else if (!strcmp(kind, "report")) {
        int pid = (int)mj_int(&d, mj_get(&d, 0, "pid"), 0);
        int items = mj_get(&d, 0, "items");
        aproc *a = find_track(pid);
        if (a && items >= 0) {
            long long hf = mj_int(&d, mj_get(&d, items, "heap_free"), -1), ha = mj_int(&d, mj_get(&d, items, "heap_arena"), -1);
            if (hf >= 0) a->heap_free = hf;
            if (ha >= 0) a->heap_arena = ha;
        }
    } else if (!strcmp(kind, "proactive_reclaim")) {
        /* donor reliability by program is learned from reclaim_ack events below */
    } else if (!strcmp(kind, "reclaim_ack")) {
        char name[48];
        mj_str(&d, mj_get(&d, 0, "name"), name, sizeof name);
        if (name[0]) {
            kb_prof_t *pf = kb_prof_get(name, 1);
            pf->asked += (uint64_t)mj_u64(&d, mj_get(&d, 0, "asked"), 0);
            pf->credited += (uint64_t)mj_u64(&d, mj_get(&d, 0, "credited"), 0);
            pf->reclaims++;
            kb_dirty = 1;
        }
    } else if (!strcmp(kind, "start")) {
        int cfgt = mj_get(&d, 0, "config");
        const char *p;
        int n;
        if (cfgt >= 0 && mj_raw(&d, mj_get(&d, cfgt, "tiers"), &p, &n) && n < (int)sizeof memgov_cfg_tiers) { memcpy(memgov_cfg_tiers, p, (size_t)n); memgov_cfg_tiers[n] = 0; }
    }
}

/* ---------- probes (typed, bounded diagnostics for controllers and AI hypotheses) ---------- */

static void probe_json(const char *probe, const char *glob, int seconds, int nmax, mw_buf *w) {
    if (!strcmp(probe, "accounting")) {
        acct_t a = take_accounting();
        mw(w, "\"page_count\":%llu,\"allocated\":%llu,\"free\":%llu,\"kernel\":%llu,\"reserved\":%llu,\"cache_shmem\":%llu,\"private_sum\":%llu,"
              "\"shm_objects\":%llu,\"residual\":%lld,\"residual_base\":%lld,\"identity_ok\":%s,\"procs_total\":%d,\"procs_listed\":%d",
           (unsigned long long)a.vm.page_count, (unsigned long long)a.vm.allocated, (unsigned long long)a.vm.free_, (unsigned long long)a.vm.kernel,
           (unsigned long long)a.vm.reserved, (unsigned long long)a.vm.cache_shmem, (unsigned long long)a.priv_sum, (unsigned long long)a.shm_total,
           (long long)a.residual, (long long)residual_base,
           a.vm.allocated + a.vm.free_ + a.vm.kernel + a.vm.reserved == a.vm.page_count ? "true" : "false", last_procs_total, last_listed);
    } else if (!strcmp(probe, "shm")) {
        uint64_t c0 = mgu_now_ns();
        uint64_t total = list_shm();
        int scanned = scan_mappers();
        mw(w, "\"total\":%llu,\"objects\":%d,\"truncated\":%s,\"scanned_processes\":%d,\"unreadable_processes\":%d,\"scan_ms\":%.3f,\"list\":[",
           (unsigned long long)total, nshm, shm_truncated ? "true" : "false", scanned, scan_failed, (double)(mgu_now_ns() - c0) / 1e6);
        for (int s = 0, k = 0; s < nshm && k < 32; ++s) {
            if (glob[0] && !mg_glob(glob, shm[s].name)) continue;
            mw(w, "%s{\"name\":", k ? "," : "");
            mw_str(w, shm[s].name);
            mw(w, ",\"kind\":\"%s\",\"size\":%llu,\"dev\":%llu,\"ino\":%llu,\"mappers\":%d,\"orphan_candidate\":%s}", shm[s].is_shm ? "shm" : "tmpfile",
               (unsigned long long)shm[s].size, (unsigned long long)shm[s].dev, (unsigned long long)shm[s].ino, shm[s].mappers,
               shm[s].is_shm && !shm[s].mappers ? "true" : "false");
            k++;
        }
        mw(w, "],\"note\":\"orphan_candidate = no process maps it now; an open fd or a later user may still need it: never removed automatically\"");
    } else if (!strcmp(probe, "maps")) {
        /* raw DCMD_PROC_MAPINFO of one process (glob = pid): used to verify the dev/ino matching */
        static procfs_mapinfo maps[256];
        char path[64];
        snprintf(path, sizeof path, "/proc/%d/ctl", atoi(glob));
        int fd = open(path, O_RDONLY), num = 0, err = fd == -1 ? errno : 0;
        if (fd != -1) { err = devctl(fd, DCMD_PROC_MAPINFO, maps, sizeof maps, &num); close(fd); }
        mw(w, "\"pid\":%d,\"error\":%d,\"mappings\":%d,\"list\":[", atoi(glob), err, num);
        for (int m = 0, k = 0; !err && m < num && m < 256 && k < 48; ++m) {
            if (!maps[m].ino) continue;
            mw(w, "%s{\"vaddr\":%llu,\"size\":%llu,\"flags\":%u,\"dev\":%llu,\"ino\":%llu}", k++ ? "," : "", (unsigned long long)maps[m].vaddr,
               (unsigned long long)maps[m].size, (unsigned)maps[m].flags, (unsigned long long)maps[m].dev, (unsigned long long)maps[m].ino);
        }
        mw(w, "]");
    } else if (!strcmp(probe, "vmstat")) {
        mw(w, "\"processes\":[");
        int k = 0;
        for (int i = 0; i < ntrack && k < 16; ++i) {
            if (glob[0] && !mg_glob(glob, track[i].name)) continue;
            mw(w, "%s{\"pid\":%d,\"name\":", k ? "," : "", track[i].pid);
            mw_str(w, track[i].name);
            mw(w, ",\"private\":%llu,\"map_shared\":%lld}", (unsigned long long)track[i].priv, (long long)vmstat_field(track[i].pid, "map_shared"));
            k++;
        }
        mw(w, "]");
    } else if (!strcmp(probe, "history")) {
        if (seconds < 1 || seconds > 40) seconds = 10;
        uint64_t from = last_t > (uint64_t)seconds * 1000000000ull ? last_t - (uint64_t)seconds * 1000000000ull : 0;
        mw(w, "\"seconds\":%d,\"series\":[", seconds);
        int k = 0;
        for (int i = 0; i < ntrack && k < 8; ++i) {
            if (!glob[0] || !mg_glob(glob, track[i].name)) continue;
            mw(w, "%s{\"pid\":%d,\"name\":", k ? "," : "", track[i].pid);
            mw_str(w, track[i].name);
            mw(w, ",\"points\":[");
            int first = 1;
            for (int s = 0; s < hist_n; ++s) {
                const hist_t *h = &hist[(hist_head - hist_n + s + HIST_N) % HIST_N];
                if (h->t < from) continue;
                mw(w, "%s[%lld,%llu]", first ? "" : ",", (long long)((int64_t)(h->t - last_t) / 1000000), (unsigned long long)hist_priv(h, track[i].pid, 0));
                first = 0;
            }
            mw(w, "]}");
            k++;
        }
        mw(w, "]");
    } else if (!strcmp(probe, "incidents")) {
        if (nmax < 1 || nmax > 8) nmax = 4;
        mw(w, "\"incidents\":[");
        int first = 1;
        for (int k = 0; k < kb_ninc && k < nmax; ++k) {
            const char *line = kb_inc[(kb_inc_head - 1 - k + KB_INC_MAX) % KB_INC_MAX];
            if (!line) continue;
            if (!first) mw(w, ",");
            mw_raw(w, line, strlen(line));
            first = 0;
        }
        mw(w, "]");
    } else if (!strcmp(probe, "profiles")) {
        mw(w, "\"profiles\":[");
        int k = 0;
        for (int i = 0; i < kb_nprof && k < 32; ++i) {
            if (glob[0] && !mg_glob(glob, kb_prof[i].name)) continue;
            mw(w, "%s{\"name\":", k ? "," : "");
            mw_str(w, kb_prof[i].name);
            mw(w, ",\"peak\":%llu,\"max_rise_bps\":%llu,\"samples\":%u,\"reclaim_asked\":%llu,\"reclaim_credited\":%llu,\"reclaims\":%u}",
               (unsigned long long)kb_prof[i].peak, (unsigned long long)kb_prof[i].max_rise_bps, kb_prof[i].obs, (unsigned long long)kb_prof[i].asked,
               (unsigned long long)kb_prof[i].credited, kb_prof[i].reclaims);
            k++;
        }
        mw(w, "],\"fingerprints\":[");
        for (int i = 0; i < kb_nfp; ++i) {
            mw(w, "%s{\"fingerprint\":", i ? "," : "");
            mw_str(w, kb_fp[i].fp);
            mw(w, ",\"count\":%u,\"last\":\"%s\"}", kb_fp[i].count, kb_fp[i].last);
        }
        mw(w, "]");
    } else if (!strcmp(probe, "rules")) {
        memgov_rules_status_t s;
        int err = memgov_devctl(DCMD_MEMGOV_RULES_STATUS, &s, sizeof s);
        mw(w, "\"error\":%d,\"set_version\":%u,\"rules\":[", err, err ? 0 : s.set_version);
        for (uint32_t i = 0; !err && i < s.nrules && i < 32; ++i) {
            mw(w, "%s{\"id\":", i ? "," : "");
            mw_str(w, s.r[i].id);
            kb_rstat_t *rs = NULL;
            for (int k = 0; k < kb_nrs; ++k) if (!strcmp(kb_rs[k].id, s.r[i].id) && kb_rs[k].version == s.r[i].version) rs = &kb_rs[k];
            mw(w, ",\"version\":%u,\"mode\":\"%s\",\"hash\":%u,\"evals\":%u,\"fires\":%u,\"shadow_fires\":%u,\"demotions\":%u,\"last_fire_ms_ago\":%lld,"
                  "\"shadow_tp\":%u,\"shadow_fa\":%u,\"active_followed\":%u,\"active_quiet\":%u}",
               s.r[i].version, mgr_mode_names[s.r[i].mode < 3 ? s.r[i].mode : 2], s.r[i].hash, s.r[i].evals, s.r[i].fires, s.r[i].shadow_fires, s.r[i].demotions,
               s.r[i].last_fire_ms_ago == 0xffffffffu ? -1ll : (long long)s.r[i].last_fire_ms_ago, rs ? rs->tp : 0, rs ? rs->fa : 0, rs ? rs->act_followed : 0,
               rs ? rs->act_quiet : 0);
        }
        mw(w, "]");
    } else if (!strcmp(probe, "ruleset")) {
        /* the validated ruleset as persisted on this target (what memgov loads at start) */
        static char text[MGR_TEXT_MAX + 64];
        size_t n = mgr_format_set(&kb_rules, text, sizeof text);
        mw(w, "\"version\":%u,\"rules\":%d,\"text\":", kb_rules.version, kb_rules.nrules);
        mw_str(w, n ? text : "");
    } else if (!strcmp(probe, "heap")) {
        mw(w, "\"processes\":[");
        int k = 0;
        for (int i = 0; i < ntrack && k < 16; ++i) {
            if (track[i].heap_free < 0 || (glob[0] && !mg_glob(glob, track[i].name))) continue;
            mw(w, "%s{\"pid\":%d,\"name\":", k ? "," : "", track[i].pid);
            mw_str(w, track[i].name);
            mw(w, ",\"private\":%llu,\"heap_free\":%lld,\"heap_arena\":%lld}", (unsigned long long)track[i].priv, (long long)track[i].heap_free, (long long)track[i].heap_arena);
            k++;
        }
        mw(w, "]");
    } else {
        mw(w, "\"error\":\"unknown probe\"");
    }
}

/* ---------- controller requests ---------- */

static void status_json(mw_buf *w) {
    memgov_status_t s;
    int err = memgov_devctl(DCMD_MEMGOV_STATUS, &s, sizeof s);
    if (err) { mw(w, "\"memgov\":{\"error\":%d}", err); return; }
    s.lease_holder[sizeof s.lease_holder - 1] = 0;
    mw(w, "\"memgov\":{\"version\":%u,\"pid\":%d,\"level\":\"%s\",\"total\":%llu,\"free\":%llu,\"dry_run\":%s,\"interval_ms\":%u,\"lease\":{\"active\":%s,\"holder\":",
       s.version, (int)s.pid, mg_level_names[s.level < 3 ? s.level : 0], (unsigned long long)s.total_bytes, (unsigned long long)s.free_bytes,
       s.dry_run ? "true" : "false", s.interval_ms, s.lease_active ? "true" : "false");
    mw_str(w, s.lease_active ? s.lease_holder : "");
    mw(w, ",\"ms_left\":%u},\"fallbacks\":%u}", s.lease_ms_left, s.fallbacks);
}

static int lease_call(client_t *c, uint32_t ms, int release, const char *mode, char *msg, size_t msgn, int *outcome) {
    memgov_lease2_msg_t m;
    memset(&m, 0, sizeof m);
    m.in.ms = release ? 0 : ms;
    m.in.priority = (uint32_t)c->priority;
    if (c->holds) { m.in.epoch = c->epoch; m.in.nonce = c->nonce; }
    snprintf(m.in.holder, sizeof m.in.holder, "%s", c->controller);
    snprintf(m.in.mode, sizeof m.in.mode, "%s", mode && mode[0] ? mode : c->role);
    int err = memgov_devctl(DCMD_MEMGOV_LEASE2, &m, sizeof m);
    if (err) { snprintf(msg, msgn, "memgov unreachable: %s", strerror(err)); *outcome = -1; return err; }
    *outcome = (int)m.out.outcome;
    m.out.message[sizeof m.out.message - 1] = 0;
    snprintf(msg, msgn, "%s", m.out.message);
    if (m.out.result == 0 && m.out.outcome != MG_L2_RELEASED) { c->holds = 1; c->epoch = m.out.epoch; c->nonce = m.out.nonce; }
    else if (m.out.outcome == MG_L2_RELEASED || m.out.outcome == MG_L2_STALE) { c->holds = 0; c->epoch = c->nonce = 0; }
    return m.out.result;
}

static void handle_request(client_t *c, char *line, size_t len) {
    static mj_tok t[2048];
    mj_doc d;
    if (mj_parse(&d, line, len, t, (int)(sizeof t / sizeof t[0])) < 0 || d.t[0].type != MJ_OBJ) { send_error(c, -1, "bad_json", "not a JSON object"); return; }
    char type[16];
    mj_str(&d, mj_get(&d, 0, "type"), type, sizeof type);
    long long seq = mj_int(&d, mj_get(&d, 0, "seq"), -1);
    if (mj_int(&d, mj_get(&d, 0, "v"), 0) != PROTO_VERSION) { send_error(c, seq, "version", "unsupported protocol version"); return; }
    if (seq < 0) { send_error(c, seq, "no_seq", "every request needs a sequence number"); return; }
    if (seq <= c->last_seq) {
        for (int k = 0; k < 16; ++k)
            if (c->acks[k].line && c->acks[k].seq == seq) { send_line(c, c->acks[k].line, strlen(c->acks[k].line), 1); return; }   /* duplicate: same answer, not re-executed */
        send_error(c, seq, "stale_seq", "sequence number already used");
        return;
    }
    c->last_seq = seq;
    char msg[200];
    if (!strcmp(type, "hello")) {
        char role[16], tel[16];
        mj_str(&d, mj_get(&d, 0, "controller"), c->controller, sizeof c->controller);
        mj_str(&d, mj_get(&d, 0, "role"), role, sizeof role);
        mj_str(&d, mj_get(&d, 0, "telemetry"), tel, sizeof tel);
        if (!c->controller[0] || (strcmp(role, "primary") && strcmp(role, "standby") && strcmp(role, "observer"))) {
            send_ack(c, seq, EINVAL, "hello needs controller and role (primary, standby or observer)", NULL);
            return;
        }
        snprintf(c->role, sizeof c->role, "%s", role);
        c->priority = (int)mj_int(&d, mj_get(&d, 0, "priority"), !strcmp(role, "primary") ? 2 : 1);
        if (c->priority < 1 || c->priority > 9) c->priority = 1;
        c->tel = !strcmp(tel, "none") ? 0 : !strcmp(tel, "events") ? 1 : 2;
        c->hello = 1;
        static char extra[2048];
        mw_buf w;
        mw_init(&w, extra, sizeof extra);
        mw(&w, "\"target\":");
        mw_str(&w, hostname_);
        mw(&w, ",\"agent\":\"%s\",\"proto\":%d,\"session\":\"%s\",\"caps\":[\"lease2\",\"command\",\"rules\",\"probe\",\"incident\",\"rule_outcome\",\"kb\"],",
           AGENT_VERSION, PROTO_VERSION, c->session);
        status_json(&w);
        mw(&w, ",\"rules\":{\"version\":%u,\"n\":%d},\"kb\":{\"incidents\":%d,\"fingerprints\":%d,\"profiles\":%d,\"dir\":", kb_rules.version, kb_rules.nrules,
           kb_ninc, kb_nfp, kb_nprof);
        mw_str(&w, kb_dir);
        mw(&w, "}");
        send_ack(c, seq, 0, "hello", w.overflow ? NULL : extra);
        return;
    }
    if (!c->hello) { send_error(c, seq, "no_hello", "send hello first"); return; }
    int observer = !strcmp(c->role, "observer");
    if (!strcmp(type, "ping")) { send_ack(c, seq, 0, "pong", NULL); return; }
    if (!strcmp(type, "bye")) {
        if (c->holds) { int oc; lease_call(c, 0, 1, NULL, msg, sizeof msg, &oc); }
        send_ack(c, seq, 0, "bye", NULL);
        return;
    }
    if (!strcmp(type, "lease")) {
        if (observer) { send_ack(c, seq, EPERM, "an observer cannot hold the lease", NULL); return; }
        char op[16], mode[16];
        mj_str(&d, mj_get(&d, 0, "op"), op, sizeof op);
        mj_str(&d, mj_get(&d, 0, "mode"), mode, sizeof mode);
        uint32_t ms = (uint32_t)mj_int(&d, mj_get(&d, 0, "ms"), 3000);
        int release = !strcmp(op, "release");
        if (!strcmp(op, "acquire")) { c->holds = 0; c->epoch = c->nonce = 0; }      /* a fresh acquisition */
        else if (!release && strcmp(op, "renew")) { send_ack(c, seq, EINVAL, "op must be acquire, renew or release", NULL); return; }
        else if (!c->holds) { send_ack(c, seq, ESTALE, "this session holds no lease", "\"outcome\":\"stale\""); return; }
        int outcome = -1;
        int err = lease_call(c, ms, release, mode, msg, sizeof msg, &outcome);
        char extra[160];
        snprintf(extra, sizeof extra, "\"outcome\":\"%s\",\"epoch\":%llu,\"holds\":%s", outcome >= 0 && outcome < 6 ? mg_l2_names[outcome] : "error",
                 (unsigned long long)c->epoch, c->holds ? "true" : "false");
        send_ack(c, seq, err, msg, extra);
        return;
    }
    if (!strcmp(type, "command")) {
        if (observer) { send_ack(c, seq, EPERM, "an observer cannot send commands", NULL); return; }
        uint64_t epoch = (uint64_t)mj_u64(&d, mj_get(&d, 0, "epoch"), 0);
        if (!c->holds || epoch != c->epoch) {
            snprintf(msg, sizeof msg, "fenced: command for epoch %llu, this session holds %s%llu", (unsigned long long)epoch, c->holds ? "epoch " : "no lease ",
                     (unsigned long long)c->epoch);
            send_ack(c, seq, ESTALE, msg, NULL);
            return;
        }
        memgov_command_msg_t m;
        memset(&m, 0, sizeof m);
        m.in.epoch = c->epoch;
        m.in.nonce = c->nonce;
        m.in.basis_t_ns = (uint64_t)mj_u64(&d, mj_get(&d, 0, "basis_t_ns"), 0);
        m.in.ttl_ms = (uint32_t)mj_int(&d, mj_get(&d, 0, "ttl_ms"), 2000);
        char op[16], cls[16];
        mj_str(&d, mj_get(&d, 0, "op"), op, sizeof op);
        mj_str(&d, mj_get(&d, 0, "cls"), cls, sizeof cls);
        m.in.op = !strcmp(op, "set_tier") ? MEMGOV_OP_SET_TIER : !strcmp(op, "set_cap") ? MEMGOV_OP_SET_CAP :
                  !strcmp(op, "reclaim") ? MEMGOV_OP_RECLAIM : !strcmp(op, "ping") ? MEMGOV_OP_PING : 99;
        m.in.cls = class_of(cls);
        m.in.tier = (uint32_t)mj_int(&d, mj_get(&d, 0, "tier"), 0);
        m.in.bytes = (uint64_t)mj_u64(&d, mj_get(&d, 0, "mib"), 0) * 1024ull * 1024ull;
        mj_str(&d, mj_get(&d, 0, "glob"), m.in.glob, sizeof m.in.glob);
        if (m.in.op == MEMGOV_OP_SET_CAP) {
            m.in.bytes = mj_u64(&d, mj_get(&d, 0, "cap"), UINT64_MAX);
            m.in.cap.pid = (int32_t)mj_int(&d, mj_get(&d, 0, "pid"), 0);
            m.in.cap.name_crc = (uint32_t)mj_u64(&d, mj_get(&d, 0, "name_crc"), 0);
            m.in.cap.start_ns = mj_u64(&d, mj_get(&d, 0, "start_ns"), 0);
            m.in.cap.expected_cap = mj_u64(&d, mj_get(&d, 0, "expected_cap"), UINT64_MAX);
        }
        snprintf(m.in.source, sizeof m.in.source, "%s", c->controller);
        mj_str(&d, mj_get(&d, 0, "reason"), m.in.reason, sizeof m.in.reason);
        int err = memgov_devctl(DCMD_MEMGOV_COMMAND, &m, sizeof m);
        if (err) { snprintf(msg, sizeof msg, "memgov unreachable: %s", strerror(err)); send_ack(c, seq, err, msg, NULL); return; }
        m.out.message[sizeof m.out.message - 1] = 0;
        char extra[48];
        snprintf(extra, sizeof extra, "\"applied\":%s", m.out.applied ? "true" : "false");
        send_ack(c, seq, m.out.result, m.out.message, extra);
        return;
    }
    if (!strcmp(type, "rules")) {
        if (observer) { send_ack(c, seq, EPERM, "an observer cannot deploy rules", NULL); return; }
        static memgov_rules_msg_t m;
        static char text[MGR_TEXT_MAX + 2];
        int tt = mj_get(&d, 0, "text");
        if (!mj_str(&d, tt, text, sizeof text)) { send_ack(c, seq, EINVAL, "rules needs text (at most 10 KiB)", NULL); return; }
        /* validate here too: the agent never forwards what it cannot parse */
        static mgr_set parsed;
        char err[160];
        if (!mgr_parse_set(&parsed, text, 0, err, sizeof err)) { send_ack(c, seq, EINVAL, err, NULL); return; }
        if (parsed.version == kb_rules.version && parsed.nrules == kb_rules.nrules) {
            int same = 1;
            for (int i = 0; i < parsed.nrules && same; ++i) same = parsed.r[i].hash == kb_rules.r[i].hash && parsed.r[i].mode == kb_rules.r[i].mode;
            if (same) { send_ack(c, seq, 0, "already installed (idempotent)", "\"installed\":true"); return; }
        }
        memset(&m, 0, sizeof m);
        if (c->holds) { m.in.epoch = c->epoch; m.in.nonce = c->nonce; }
        size_t n = strlen(text);
        memcpy(m.in.text, text, n);
        m.in.len = (uint32_t)n;
        int e = memgov_devctl(DCMD_MEMGOV_RULES, &m, sizeof m);
        if (e) { snprintf(msg, sizeof msg, "memgov unreachable: %s", strerror(e)); send_ack(c, seq, e, msg, NULL); return; }
        m.out.message[sizeof m.out.message - 1] = 0;
        int persisted = -1;
        if (!m.out.result) {
            kb_rules = parsed;
            persisted = persist_ruleset(&kb_rules);
        }
        char extra[96];
        snprintf(extra, sizeof extra, "\"installed\":%s,\"set_version\":%u,\"persisted\":%s", m.out.result ? "false" : "true", m.out.set_version,
                 persisted == 0 ? "true" : "false");
        send_ack(c, seq, m.out.result, m.out.message, extra);
        return;
    }
    if (!strcmp(type, "probe")) {
        uint64_t now = mgu_now_ms();
        if (now - c->probe_window >= 1000) { c->probe_window = now; c->probes = 0; }
        if (++c->probes > 4) { send_ack(c, seq, EAGAIN, "probe rate limit: at most 4 per second", NULL); return; }
        char probe[24], glob[48];
        mj_str(&d, mj_get(&d, 0, "probe"), probe, sizeof probe);
        mj_str(&d, mj_get(&d, 0, "glob"), glob, sizeof glob);
        int seconds = (int)mj_int(&d, mj_get(&d, 0, "seconds"), 10), nmax = (int)mj_int(&d, mj_get(&d, 0, "n"), 4);
        static char extra[24 * 1024];
        mw_buf w;
        mw_init(&w, extra, sizeof extra);
        uint64_t c0 = mgu_now_ns();
        mw(&w, "\"probe\":\"%s\",\"data\":{", probe);
        probe_json(probe, glob, seconds, nmax, &w);
        mw(&w, "},\"cost_us\":%llu", (unsigned long long)((mgu_now_ns() - c0) / 1000));
        if (w.overflow) { send_ack(c, seq, E2BIG, "probe result too large", NULL); return; }
        /* the ack line can exceed the cached-ack size; send directly, cache a short form */
        static char buf[25 * 1024];
        mw_buf b;
        env(&b, buf, sizeof buf, "ack");
        mw(&b, ",\"re\":%lld,\"ok\":true,\"code\":0,\"message\":\"probe\",", seq);
        mw_raw(&b, extra, w.len);
        mw(&b, "}");
        send_line(c, buf, b.len, 1);
        return;
    }
    send_error(c, seq, "unknown_type", type);
}

static void on_client_line(void *ctx, char *line, size_t len) { handle_request((client_t *)ctx, line, len); }

static void client_close(client_t *c) {
    /* The controller is gone (link died, crashed, quit): give the lease back at once, so memgov's own
     * rules (or a standby controller) take over without waiting for the lease to expire. */
    if (c->holds) {
        char msg[128];
        int oc;
        lease_call(c, 0, 1, NULL, msg, sizeof msg, &oc);
        logv("agent: %s disconnected while holding the lease: released (%s)\n", c->controller, msg);
    }
    close(c->fd);
    client_reset(c);
}

/* ---------- daemon ---------- */

static int stream_pipe[2] = { -1, -1 };

static void write_all(int fd, const char *p, size_t n) {
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w <= 0) { if (errno == EINTR) continue; return; }
        p += w;
        n -= (size_t)w;
    }
}

/* Reads memgov's telemetry stream (a blocking read on the resource manager) and hands it to the main
 * loop through a pipe. If the main loop falls behind, memgov's own ring drops the oldest records for
 * this reader: memgov is never blocked by the agent. */
static void *stream_thread(void *arg) {
    (void)arg;
    static char buf[16384];
    int first = 1;
    while (!stop_requested) {
        int fd = open(MEMGOV_PATH, O_RDONLY);
        if (fd == -1) { mgu_sleep_ms(1000); continue; }
        memgov_stream_t s = { .backlog = first ? 0 : 256 };
        first = 0;
        if (devctl(fd, DCMD_MEMGOV_STREAM, &s, sizeof s, NULL) != EOK) { close(fd); mgu_sleep_ms(1000); continue; }
        static const char up[] = "{\"type\":\"agent\",\"kind\":\"memgov_up\"}\n";
        write_all(stream_pipe[1], up, sizeof up - 1);
        for (;;) {
            ssize_t n = read(fd, buf, sizeof buf);
            if (n <= 0) break;
            write_all(stream_pipe[1], buf, (size_t)n);
        }
        close(fd);
        static const char down[] = "{\"type\":\"agent\",\"kind\":\"memgov_down\"}\n";
        write_all(stream_pipe[1], down, sizeof down - 1);
        mgu_sleep_ms(500);
    }
    return NULL;
}

static void on_stream_line(void *ctx, char *line, size_t len) {
    (void)ctx;
    if (!strncmp(line, "{\"type\":\"agent\"", 15)) {
        char buf[256];
        mw_buf w;
        env(&w, buf, sizeof buf, "agent");
        mw(&w, ",\"kind\":\"%s\"}", strstr(line, "memgov_up") ? "memgov_up" : "memgov_down");
        broadcast(buf, w.len, 1, 0);
        if (strstr(line, "memgov_down") && mg_fd >= 0) { close(mg_fd); mg_fd = -1; }
        return;
    }
    on_record(line, len);
}

static void heartbeat(void) {
    memgov_status_t s;
    int err = memgov_devctl(DCMD_MEMGOV_STATUS, &s, sizeof s);
    for (int i = 0; i < MAX_CLIENTS; ++i) {
        client_t *c = &clients[i];
        if (c->fd < 0 || !c->hello) continue;
        char buf[512];
        mw_buf w;
        env(&w, buf, sizeof buf, "hb");
        if (err) mw(&w, ",\"memgov\":false");
        else {
            s.lease_holder[sizeof s.lease_holder - 1] = 0;
            mw(&w, ",\"memgov\":true,\"level\":\"%s\",\"free\":%llu,\"total\":%llu,\"lease\":{\"active\":%s,\"holder\":", mg_level_names[s.level < 3 ? s.level : 0],
               (unsigned long long)s.free_bytes, (unsigned long long)s.total_bytes, s.lease_active ? "true" : "false");
            mw_str(&w, s.lease_active ? s.lease_holder : "");
            mw(&w, ",\"ms_left\":%u},\"fallbacks\":%u", s.lease_ms_left, s.fallbacks);
        }
        mw(&w, ",\"you_hold\":%s,\"epoch\":%llu,\"queue\":%llu,\"tel_dropped\":%lu,\"incident_open\":%s}", c->holds ? "true" : "false",
           (unsigned long long)c->epoch, (unsigned long long)(c->qlen - c->qoff), c->tel_dropped, inc.open ? "true" : "false");
        send_line(c, buf, w.len, 1);
    }
}

static int open_listener(void) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd == -1) return -1;
    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    snprintf(a.sun_path, sizeof a.sun_path, "%s", sock_path);
    unlink(sock_path);
    mode_t old = umask(077);                /* only root may connect: authorization for local controllers */
    int r = bind(fd, (struct sockaddr *)&a, (socklen_t)SUN_LEN(&a));
    umask(old);
    if (r == -1 || listen(fd, 4) == -1) { close(fd); return -1; }
    fcntl(fd, F_SETFL, O_NONBLOCK);
    return fd;
}

static void on_signal(int sig) { (void)sig; stop_requested = 1; }

static int daemon_main(void) {
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGHUP, SIG_IGN);
    gethostname(hostname_, sizeof hostname_);
    for (int i = 0; i < MAX_CLIENTS; ++i) client_reset(&clients[i]);
    mkdir(kb_dir, 0700);
    kb_load();
    if (pipe(stream_pipe) == -1) { perror("memgov-agent: pipe"); return 1; }
    listen_fd = open_listener();
    if (listen_fd == -1) { fprintf(stderr, "memgov-agent: cannot listen on %s: %s\n", sock_path, strerror(errno)); return 1; }
    pthread_t th;
    if (pthread_create(&th, NULL, stream_thread, NULL) != 0) { perror("memgov-agent: thread"); return 1; }
    static char sbuf[16384];
    mgu_lines sl;
    mgu_lines_init(&sl, sbuf, sizeof sbuf);
    fprintf(stdout, "memgov-agent: listening on %s, knowledge in %s\n", sock_path, kb_dir);
    fflush(stdout);
    uint64_t last_hb = 0, last_acct = 0;
    while (!stop_requested) {
        struct pollfd pf[2 + MAX_CLIENTS];
        int map[2 + MAX_CLIENTS];
        int n = 0;
        pf[n].fd = stream_pipe[0]; pf[n].events = POLLIN; map[n++] = -1;
        pf[n].fd = listen_fd; pf[n].events = POLLIN; map[n++] = -2;
        for (int i = 0; i < MAX_CLIENTS; ++i) {
            if (clients[i].fd < 0) continue;
            pf[n].fd = clients[i].fd;
            pf[n].events = POLLIN | (clients[i].qlen > clients[i].qoff ? POLLOUT : 0);
            map[n++] = i;
        }
        int r = poll(pf, (unsigned)n, 200);
        if (r < 0 && errno != EINTR) break;
        for (int k = 0; r > 0 && k < n; ++k) {
            if (!pf[k].revents) continue;
            if (map[k] == -1) {
                char buf[16384];
                ssize_t got = read(stream_pipe[0], buf, sizeof buf);
                if (got > 0) mgu_lines_feed(&sl, buf, (size_t)got, on_stream_line, NULL);
            } else if (map[k] == -2) {
                int fd = accept(listen_fd, NULL, NULL);
                if (fd == -1) continue;
                int slot = -1;
                for (int i = 0; i < MAX_CLIENTS; ++i) if (clients[i].fd < 0) { slot = i; break; }
                if (slot < 0) { static const char full[] = "{\"v\":1,\"type\":\"error\",\"code\":\"busy\",\"message\":\"too many controllers\"}\n"; write_all(fd, full, sizeof full - 1); close(fd); continue; }
                client_t *c = &clients[slot];
                client_reset(c);
                c->fd = fd;
                c->inbuf = malloc(IN_LINE_MAX);
                c->q = malloc(OUTQ_CAP);
                if (!c->inbuf || !c->q) { close(fd); client_reset(c); continue; }
                mgu_lines_init(&c->in, c->inbuf, IN_LINE_MAX);
                fcntl(fd, F_SETFL, O_NONBLOCK);
                mgu_hex64(mgu_now_ns() ^ ((uint64_t)slot << 56) ^ (uint64_t)fd, c->session);
                c->last_seq = 0;
            } else {
                client_t *c = &clients[map[k]];
                if (pf[k].revents & (POLLIN | POLLHUP | POLLERR)) {
                    char buf[8192];
                    ssize_t got = read(c->fd, buf, sizeof buf);
                    if (got <= 0) { client_close(c); continue; }
                    mgu_lines_feed(&c->in, buf, (size_t)got, on_client_line, c);
                }
                if (c->fd >= 0 && (pf[k].revents & POLLOUT)) flush_client(c);
            }
        }
        for (int i = 0; i < MAX_CLIENTS; ++i) if (clients[i].fd >= 0) flush_client(&clients[i]);
        uint64_t now = mgu_now_ms();
        if (now - last_hb >= 1000) { heartbeat(); last_hb = now; }
        if (have_sample && now - last_acct >= 10000) { record_accounting(); last_acct = now; }
        if (kb_dirty && now - kb_saved_ms >= 60000) kb_save();
    }
    for (int i = 0; i < MAX_CLIENTS; ++i) if (clients[i].fd >= 0) client_close(&clients[i]);
    if (kb_dirty) kb_save();
    unlink(sock_path);
    return 0;
}

/* ---------- link: stdin/stdout <-> daemon (what ssh runs for a remote controller) ---------- */

static int link_main(void) {
    signal(SIGPIPE, SIG_IGN);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    snprintf(a.sun_path, sizeof a.sun_path, "%s", sock_path);
    if (fd == -1 || connect(fd, (struct sockaddr *)&a, (socklen_t)SUN_LEN(&a)) == -1) {
        printf("{\"v\":1,\"type\":\"error\",\"code\":\"no_agent\",\"message\":\"memgov-agent is not running (%s)\"}\n", strerror(errno));
        fflush(stdout);
        return 1;
    }
    char buf[16384];
    for (;;) {
        struct pollfd pf[2] = { { 0, POLLIN, 0 }, { fd, POLLIN, 0 } };
        if (poll(pf, 2, -1) < 0) { if (errno == EINTR) continue; break; }
        if (pf[0].revents) {
            ssize_t n = read(0, buf, sizeof buf);
            if (n <= 0) break;
            write_all(fd, buf, (size_t)n);
        }
        if (pf[1].revents) {
            ssize_t n = read(fd, buf, sizeof buf);
            if (n <= 0) break;
            write_all(1, buf, (size_t)n);
        }
    }
    close(fd);
    return 0;
}

/* ---------- test helper: a named shm object left behind without unlink ---------- */

static int test_shm(const char *name, unsigned mib, unsigned hold_s) {
    char path[80];
    snprintf(path, sizeof path, "/%s", name);
    int fd = shm_open(path, O_RDWR | O_CREAT, 0600);
    if (fd == -1) { perror("shm_open"); return 1; }
    size_t len = (size_t)mib * 1024 * 1024;
    if (ftruncate(fd, (off_t)len) == -1) { perror("ftruncate"); return 1; }
    void *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) { perror("mmap"); return 1; }
    memset(p, 0x5a, len);
    printf("test-shm: %s %u MiB mapped by pid %d for %u s\n", path, mib, (int)getpid(), hold_s);
    fflush(stdout);
    sleep(hold_s);
    munmap(p, len);
    close(fd);
    printf("test-shm: unmapped and closed WITHOUT unlink (remove with: rm /dev/shmem/%s)\n", name);
    return 0;
}

static int probe_main(const char *probe, const char *glob) {
    /* standalone: build the process view from one memgov sample, then answer */
    int fd = open(MEMGOV_PATH, O_RDONLY);
    if (fd != -1) {
        memgov_stream_t s = { .backlog = 1 };
        if (devctl(fd, DCMD_MEMGOV_STREAM, &s, sizeof s, NULL) == EOK) {
            static char buf[16384];
            for (int tries = 0; tries < 4; ++tries) {
                ssize_t n = read(fd, buf, sizeof buf - 1);
                if (n <= 0) break;
                buf[n] = 0;
                if (strstr(buf, "\"type\":\"sample\"")) {
                    char *nl = strchr(buf, '\n');
                    on_record(buf, nl ? (size_t)(nl - buf) : (size_t)n);
                    break;
                }
            }
        }
        close(fd);
    }
    kb_load();
    static char out[64 * 1024];
    mw_buf w;
    mw_init(&w, out, sizeof out);
    uint64_t c0 = mgu_now_ns();
    mw(&w, "{\"probe\":\"%s\",\"tracked\":%d,", probe, ntrack);
    probe_json(probe, glob ? glob : "", 10, 4, &w);
    mw(&w, ",\"cost_us\":%llu}\n", (unsigned long long)((mgu_now_ns() - c0) / 1000));
    fputs(w.overflow ? "{\"error\":\"too large\"}\n" : out, stdout);
    return 0;
}

int main(int argc, char **argv) {
    int link = 0;
    const char *probe = NULL, *glob = NULL;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--link")) link = 1;
        else if (!strcmp(argv[i], "-k") && i + 1 < argc) kb_dir = argv[++i];
        else if (!strcmp(argv[i], "-s") && i + 1 < argc) sock_path = argv[++i];
        else if (!strcmp(argv[i], "-v")) verbose = 1;
        else if (!strcmp(argv[i], "--probe") && i + 1 < argc) { probe = argv[++i]; if (i + 1 < argc && argv[i + 1][0] != '-') glob = argv[++i]; }
        else if (!strcmp(argv[i], "--test-shm") && i + 3 < argc) return test_shm(argv[i + 1], (unsigned)atoi(argv[i + 2]), (unsigned)atoi(argv[i + 3]));
        else if (!strcmp(argv[i], "--signal") && i + 2 < argc) {
            /* experiments: signal a process and print the target's monotonic time of the signal, so that
             * fallback latencies can be measured on the same clock as memgov's records */
            uint64_t t = mgu_now_ns();
            int r = kill((pid_t)atoi(argv[i + 1]), atoi(argv[i + 2]));
            printf("{\"t_ns\":%llu,\"pid\":%d,\"signal\":%d,\"ok\":%s}\n", (unsigned long long)t, atoi(argv[i + 1]), atoi(argv[i + 2]), r == 0 ? "true" : "false");
            return r == 0 ? 0 : 1;
        }
        else {
            fprintf(stderr, "usage: memgov-agent [-k kb_dir] [-s socket] [-v]\n       memgov-agent --link [-s socket]\n"
                            "       memgov-agent --probe accounting|shm|vmstat|history|incidents|profiles|rules|heap [glob]\n"
                            "       memgov-agent --test-shm <name> <MiB> <hold_s>\n       memgov-agent --signal <pid> <signo>\n");
            return 2;
        }
    }
    if (link) return link_main();
    if (probe) return probe_main(probe, glob);
    return daemon_main();
}
