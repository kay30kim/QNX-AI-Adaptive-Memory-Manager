/*
 * memgov_invest.h - the deterministic incident investigator (portable C99, no QNX calls).
 *
 * Input: what memgov-agent measured around an incident (free RAM before and at its worst, each
 * process's private memory before and now, shared-memory objects, the memory accounting residual,
 * heap reports from cooperative processes). Output: one finding with an enumerated cause, the
 * evidence behind it, how much of the memory consumed it explains, and what it leaves unexplained.
 *
 * The causes are the failure modes this project knows how to recognize; anything else is reported
 * as unexplained, never guessed. Accounting rule: shared memory is counted once per object (from the
 * /dev/shmem listing), never per mapping, and private memory comes from PRIVATE_MEM (which excludes
 * shared mappings), so the two never double-count. The residual (allocated RAM not attributed to
 * either) has a nonzero baseline (code, kernel-side allocations); only its growth is evidence.
 */
#ifndef MEMGOV_INVEST_H
#define MEMGOV_INVEST_H

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define MGI_MAX_PROCS 64
#define MGI_NAME 48
#define MGI_MIB (1024ull * 1024ull)

enum { MGI_UNKNOWN = 0, MGI_BURST, MGI_LEAK, MGI_AGGREGATE, MGI_SHM, MGI_SHM_ORPHAN, MGI_FRAGMENTATION, MGI_UNATTRIBUTED, MGI_CONTIG, MGI_NCAUSE };
static const char *const mgi_cause_names[MGI_NCAUSE] __attribute__((unused)) = {
    "unexplained", "demand_burst", "private_leak", "aggregate_demand", "shared_memory", "orphaned_shared_memory",
    "heap_fragmentation", "unattributed_growth", "contiguous_allocation" };

enum { MGI_T_LOW = 0, MGI_T_CRITICAL, MGI_T_LEAK, MGI_T_TERMINATE, MGI_T_GRANT_DENIED, MGI_T_CONTIG, MGI_T_PROBE, MGI_NTRIG };
static const char *const mgi_trigger_names[MGI_NTRIG] __attribute__((unused)) = {
    "level_low", "level_critical", "leak_freeze", "terminate", "grant_denied", "contig_alloc_fail", "probe" };

typedef struct {
    char name[MGI_NAME];
    int pid, cls, protected_;
    uint64_t priv_now, priv_before;
    uint64_t age_ms;                /* since it got its name; UINT64_MAX if it predates the window's history */
    int64_t map_shared;             /* bytes, -1 unknown */
    int64_t heap_free, heap_arena;  /* from cooperative heap reports, -1 unknown */
    uint64_t reclaimable;
    int leak_capped;                /* memgov froze it as a leak */
} mgi_proc;

typedef struct {
    int trigger;
    uint64_t total, free_before, free_min;
    uint64_t window_ms;
    int nprocs;
    mgi_proc p[MGI_MAX_PROCS];
    int64_t shm_now, shm_before;    /* bytes in /dev/shmem objects; -1 unknown */
    int64_t orphan_bytes;           /* objects no process maps, -1 not checked */
    int orphan_count;
    char orphan_name[MGI_NAME];
    int64_t residual_now, residual_base;   /* allocated - private - shm, -1 unknown */
    int contig_failures;
} mgi_input;

typedef struct { char key[24]; int64_t value; } mgi_ev;

typedef struct {
    int cause;
    int confidence;                 /* 0..100: share of the consumed memory the cause explains, capped */
    uint64_t demand;                /* free RAM consumed over the window (free_before - free_min) */
    uint64_t explained;
    int64_t unexplained;
    char suspects[3][MGI_NAME];
    int nsuspects;
    char fingerprint[128];
    char summary[240];
    mgi_ev ev[12];
    int nev;
    int alt[3];                     /* other causes that also hold, by score */
    int nalt;
} mgi_finding;

static inline void mgi_add_ev(mgi_finding *f, const char *k, int64_t v) {
    if (f->nev >= 12) return;
    snprintf(f->ev[f->nev].key, sizeof f->ev[f->nev].key, "%s", k);
    f->ev[f->nev++].value = v;
}

static inline int64_t mgi_growth(const mgi_proc *p) { return (int64_t)p->priv_now - (int64_t)p->priv_before; }

/* Investigates one incident. Deterministic: the same input always gives the same finding. */
static inline void mgi_investigate(const mgi_input *in, mgi_finding *f) {
    memset(f, 0, sizeof *f);
    uint64_t demand = in->free_before > in->free_min ? in->free_before - in->free_min : 0;
    f->demand = demand;
    /* growth by process, top three */
    int top[3] = { -1, -1, -1 };
    int64_t total_growth = 0;
    for (int i = 0; i < in->nprocs; ++i) {
        int64_t g = mgi_growth(&in->p[i]);
        if (g <= 0) continue;
        total_growth += g;
        for (int k = 0; k < 3; ++k) {
            if (top[k] < 0 || g > mgi_growth(&in->p[top[k]])) {
                for (int m = 2; m > k; --m) top[m] = top[m - 1];
                top[k] = i;
                break;
            }
        }
    }
    uint64_t base = demand > 16 * MGI_MIB ? demand : 16 * MGI_MIB;   /* tiny drops: judge against 16 MiB */
    int64_t g0 = top[0] >= 0 ? mgi_growth(&in->p[top[0]]) : 0;
    int64_t shm_growth = in->shm_now >= 0 && in->shm_before >= 0 ? in->shm_now - in->shm_before : 0;
    int64_t res_growth = in->residual_now >= 0 && in->residual_base >= 0 ? in->residual_now - in->residual_base : 0;

    /* Scores: explained bytes for each cause that holds. */
    uint64_t score[MGI_NCAUSE] = { 0 };
    if (top[0] >= 0 && (uint64_t)g0 * 2 >= base) {
        const mgi_proc *p = &in->p[top[0]];
        int recent = p->age_ms != UINT64_MAX && p->age_ms <= in->window_ms + 30000;
        if (p->leak_capped || in->trigger == MGI_T_LEAK) score[MGI_LEAK] = (uint64_t)g0;
        else if (recent) score[MGI_BURST] = (uint64_t)g0;
        else score[MGI_LEAK] = (uint64_t)g0 * 9 / 10;     /* sustained growth of a long-lived process */
    }
    if (top[0] >= 0 && (uint64_t)g0 * 2 < base && (uint64_t)total_growth * 5 >= base * 3) score[MGI_AGGREGATE] = (uint64_t)total_growth;
    if (shm_growth > 0 && (uint64_t)shm_growth * 5 >= base * 2) {
        if (in->orphan_bytes > 0 && in->orphan_bytes * 2 >= shm_growth) score[MGI_SHM_ORPHAN] = (uint64_t)shm_growth;
        else score[MGI_SHM] = (uint64_t)shm_growth;
    } else if (in->orphan_bytes >= (int64_t)(16 * MGI_MIB)) score[MGI_SHM_ORPHAN] = (uint64_t)in->orphan_bytes / 2;  /* old orphans: a standing cost */
    for (int i = 0; i < in->nprocs; ++i) {
        const mgi_proc *p = &in->p[i];
        if (p->heap_free >= (int64_t)(16 * MGI_MIB) && (uint64_t)p->heap_free * 10 >= p->priv_now * 3)
            if ((uint64_t)p->heap_free > score[MGI_FRAGMENTATION]) score[MGI_FRAGMENTATION] = (uint64_t)p->heap_free / 2;
    }
    int64_t attributed = (int64_t)(score[MGI_BURST] + score[MGI_LEAK] + score[MGI_AGGREGATE]) + (shm_growth > 0 ? shm_growth : 0);
    if (res_growth >= (int64_t)(32 * MGI_MIB) && (uint64_t)res_growth * 10 >= base * 3 && attributed < (int64_t)demand)
        score[MGI_UNATTRIBUTED] = (uint64_t)res_growth;
    if (in->contig_failures > 0 && in->trigger == MGI_T_CONTIG) score[MGI_CONTIG] = base;

    int best = MGI_UNKNOWN;
    for (int c = 1; c < MGI_NCAUSE; ++c) if (score[c] > score[best]) best = c;
    for (int c = 1; c < MGI_NCAUSE && f->nalt < 3; ++c) if (c != best && score[c]) f->alt[f->nalt++] = c;
    f->cause = best;

    /* What is explained: the main cause, plus every other measured contribution (not double counted:
     * private growth and shm growth are disjoint by construction). */
    uint64_t explained = 0;
    if (best == MGI_BURST || best == MGI_LEAK) explained = (uint64_t)g0;
    else if (best == MGI_AGGREGATE) explained = (uint64_t)total_growth;
    else if (best == MGI_SHM || best == MGI_SHM_ORPHAN) explained = shm_growth > 0 ? (uint64_t)shm_growth : (uint64_t)(in->orphan_bytes > 0 ? in->orphan_bytes : 0);
    else if (best == MGI_UNATTRIBUTED) explained = (uint64_t)res_growth;
    else if (best == MGI_FRAGMENTATION) explained = score[MGI_FRAGMENTATION];
    if (best != MGI_SHM && best != MGI_SHM_ORPHAN && shm_growth > 0) explained += (uint64_t)shm_growth;
    if (best != MGI_BURST && best != MGI_LEAK && best != MGI_AGGREGATE && best != MGI_UNATTRIBUTED && total_growth > 0) explained += (uint64_t)total_growth;
    f->explained = explained;
    f->unexplained = (int64_t)demand - (int64_t)explained;
    uint64_t conf = demand ? explained * 100 / demand : (best ? 50 : 0);
    if (conf > 95) conf = 95;
    if (best == MGI_UNKNOWN) conf = 0;
    if (best == MGI_SHM_ORPHAN && in->orphan_bytes < 0) conf /= 2;
    f->confidence = (int)conf;

    /* suspects: the processes that grew most (or the orphan object) */
    if (best == MGI_SHM_ORPHAN && in->orphan_name[0]) snprintf(f->suspects[f->nsuspects++], MGI_NAME, "shm:%s", in->orphan_name);
    for (int k = 0; k < 3 && f->nsuspects < 3; ++k) {
        if (top[k] < 0) break;
        if (best != MGI_AGGREGATE && k > 0 && (uint64_t)mgi_growth(&in->p[top[k]]) * 4 < demand) break;
        snprintf(f->suspects[f->nsuspects++], MGI_NAME, "%s", in->p[top[k]].name);
    }
    /* fingerprint: cause, main suspect, trigger. Stable across runs (no pids, no sizes). */
    snprintf(f->fingerprint, sizeof f->fingerprint, "%s:%s:%s", mgi_cause_names[best], f->nsuspects ? f->suspects[0] : "-", mgi_trigger_names[in->trigger]);

    mgi_add_ev(f, "demand_bytes", (int64_t)demand);
    mgi_add_ev(f, "free_min_bytes", (int64_t)in->free_min);
    if (top[0] >= 0) {
        mgi_add_ev(f, "top_growth_bytes", g0);
        mgi_add_ev(f, "top_age_ms", in->p[top[0]].age_ms == UINT64_MAX ? -1 : (int64_t)in->p[top[0]].age_ms);
    }
    mgi_add_ev(f, "private_growth_bytes", total_growth);
    if (in->shm_now >= 0) mgi_add_ev(f, "shm_bytes", in->shm_now);
    if (in->shm_now >= 0 && in->shm_before >= 0) mgi_add_ev(f, "shm_growth_bytes", shm_growth);
    if (in->orphan_bytes >= 0) mgi_add_ev(f, "orphan_bytes", in->orphan_bytes);
    if (in->residual_now >= 0 && in->residual_base >= 0) mgi_add_ev(f, "residual_growth_bytes", res_growth);
    if (score[MGI_FRAGMENTATION]) mgi_add_ev(f, "heap_free_bytes", (int64_t)score[MGI_FRAGMENTATION] * 2);
    mgi_add_ev(f, "unexplained_bytes", f->unexplained);

    const char *who = f->nsuspects ? f->suspects[0] : "-";
    switch (best) {
    case MGI_BURST: snprintf(f->summary, sizeof f->summary, "%s started %llu ms before and grew %llu MiB: a demand burst", who,
                             (unsigned long long)in->p[top[0]].age_ms, (unsigned long long)((uint64_t)g0 / MGI_MIB)); break;
    case MGI_LEAK: snprintf(f->summary, sizeof f->summary, "%s grew %llu MiB without releasing: private-memory leak", who, (unsigned long long)((uint64_t)g0 / MGI_MIB)); break;
    case MGI_AGGREGATE: snprintf(f->summary, sizeof f->summary, "no single cause: %llu MiB of growth spread over several processes", (unsigned long long)((uint64_t)total_growth / MGI_MIB)); break;
    case MGI_SHM: snprintf(f->summary, sizeof f->summary, "shared-memory objects grew %llu MiB (invisible to PRIVATE_MEM and RLIMIT_DATA)", (unsigned long long)((uint64_t)shm_growth / MGI_MIB)); break;
    case MGI_SHM_ORPHAN: snprintf(f->summary, sizeof f->summary, "%d shared-memory object(s), %lld MiB, mapped by no process (possibly orphaned; never removed automatically)",
                                  in->orphan_count, (long long)(in->orphan_bytes / (int64_t)MGI_MIB)); break;
    case MGI_FRAGMENTATION: snprintf(f->summary, sizeof f->summary, "a heap holds %llu MiB free that it cannot return: fragmentation", (unsigned long long)(score[MGI_FRAGMENTATION] * 2 / MGI_MIB)); break;
    case MGI_UNATTRIBUTED: snprintf(f->summary, sizeof f->summary, "allocated RAM grew %lld MiB that neither private memory nor /dev/shmem explains", (long long)(res_growth / (int64_t)MGI_MIB)); break;
    case MGI_CONTIG: snprintf(f->summary, sizeof f->summary, "a physically contiguous allocation failed while free RAM was %llu MiB", (unsigned long long)(in->free_min / MGI_MIB)); break;
    default: snprintf(f->summary, sizeof f->summary, "no known cause explains the %llu MiB consumed", (unsigned long long)(demand / MGI_MIB)); break;
    }
}

#endif
