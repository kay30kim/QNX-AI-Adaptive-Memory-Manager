/* C port of Studio's optimizer.rs: trend/peak model, simulator and grid planner.
 * No MILP library, threads or I/O. Fixed storage; the caller supplies a deadline.
 * Predictions are costs, not measured savings. Only the governor enforces policy. */
#ifndef MEMGOV_SOLVER_H
#define MEMGOV_SOLVER_H

#include "../memgov/memgov_policy.h"
#include "../common/mg_json.h"
#include "../common/mg_util.h"
#include <math.h>
#include <limits.h>

#define MGS_PROCS 256
#define MGS_HISTORY 128
#define MGS_HORIZON 30
#define MGS_CAPS 3

typedef struct { uint64_t t, bytes; } mgs_point;
typedef struct {
    int pid, cls, leak, remote, n, head;
    char name[MG_NAME];
    uint64_t start, cap, seen;
    mgs_point history[MGS_HISTORY];
} mgs_proc;
typedef struct {
    int pid, cls, freezable, remote;
    char name[MG_NAME];
    uint64_t start, cap;
    double current, peak, slope;
} mgs_model;
typedef struct { int pid; uint64_t cap; } mgs_cap;
typedef struct { unsigned tier[2]; int ncap; mgs_cap caps[MGS_CAPS]; } mgs_plan;
typedef struct { double cost, min_free, deficit[3], budget[3]; } mgs_score;
typedef struct {
    uint64_t t, governor, total, free, cap_min, epoch;
    unsigned tier[2], bounds[2][2];
    double reserve;
} mgs_observation;
typedef struct {
    mgs_observation obs;
    mgs_proc procs[MGS_PROCS];
    int n, samples;
    uint64_t first_t, received_ms;
} mgs_state;
typedef struct {
    mgs_plan current, best;
    mgs_score before, after;
    unsigned candidates;
    int timed_out;
} mgs_result;

/* Telemetry numbers must be integers, not missing fields silently read as zero. */
static inline uint64_t mgs_uint(const mj_doc *d, int tok) {
    if (tok < 0 || d->t[tok].type != MJ_PRIM) return UINT64_MAX;
    uint64_t v = 0;
    for (int i = d->t[tok].start; i < d->t[tok].end; ++i) {
        unsigned digit = (unsigned)(d->js[i] - '0');
        if (digit > 9 || v > (UINT64_MAX - digit) / 10) return UINT64_MAX;
        v = v * 10 + digit;
    }
    return v;
}
static inline uint64_t mgs_field(const mj_doc *d, int obj, const char *key) {
    return mgs_uint(d, mj_get(d, obj, key));
}
static inline const mgs_point *mgs_at(const mgs_proc *p, int i) {
    return &p->history[(p->head - p->n + i + MGS_HISTORY) % MGS_HISTORY];
}
static inline void mgs_forget(mgs_state *s, int pid) {
    for (int i = 0; i < s->n; ++i)
        if (s->procs[i].pid == pid) {
            s->procs[i] = s->procs[--s->n];
            s->samples = 0; /* fit only after fresh evidence following exec/exit */
            s->first_t = 0;
            break;
        }
}

/* Ingest at most two samples/second, retaining up to 60 s. No history crosses a
 * governor restart, process identity change, reordered stream or >2 s gap. */
static inline int mgs_sample(mgs_state *s, const mj_doc *d, int rec, unsigned reserve_mib) {
    mgs_observation o = {0};
    o.t = mgs_field(d, rec, "t_ns");
    o.governor = mgs_field(d, rec, "governor_start_ns");
    o.total = mgs_field(d, rec, "total"); o.free = mgs_field(d, rec, "free");
    int config = mj_get(d, rec, "config"), tiers = mj_get(d, rec, "tiers");
    int bounds = mj_get(d, config, "tier_bounds"), levels = mj_get(d, config, "levels_pct_free");
    uint64_t critical = mgs_field(d, levels, "critical_exit");
    o.cap_min = mgs_field(d, config, "cap_min");
    o.epoch = mgs_field(d, mj_get(d, rec, "control"), "epoch");
    if (!o.t || o.t == UINT64_MAX || !o.governor || o.governor == UINT64_MAX ||
        !o.total || o.total > (1ull << 53) || o.free > o.total || critical > 100 ||
        o.cap_min > o.total || o.epoch == UINT64_MAX || mj_bool(d, mj_get(d, rec, "dry_run"), 1)) goto invalid;
    o.reserve = fmax((double)reserve_mib * MG_MIB, o.total * critical / 100.0 + 16.0 * MG_MIB);
    if (o.reserve > o.total) goto invalid;
    for (int k = 0; k < 2; ++k) {
        const char *name = k ? "background" : "normal";
        int b = mj_get(d, bounds, name);
        uint64_t lo = mgs_uint(d, mj_at(d, b, 0)), hi = mgs_uint(d, mj_at(d, b, 1));
        uint64_t tier = mgs_field(d, tiers, name);
        if (mj_len(d, b) != 2 || lo > hi || hi > 1000 || tier < lo || tier > hi) goto invalid;
        o.bounds[k][0] = (unsigned)lo; o.bounds[k][1] = (unsigned)hi; o.tier[k] = (unsigned)tier;
    }
    if (s->obs.t && (s->obs.governor != o.governor || s->obs.total != o.total ||
        o.t <= s->obs.t || o.t - s->obs.t > 2000000000ull)) memset(s, 0, sizeof *s);
    if (s->obs.t && o.t - s->obs.t < 500000000ull) return 0;
    int arr = mj_get(d, rec, "procs"), count = mj_len(d, arr);
    if (arr < 0 || d->t[arr].type != MJ_ARR || count > MGS_PROCS) goto invalid;
    /* An incomplete process list cannot predict critical demand safely. */
    uint64_t listed = mgs_field(d, rec, "procs_total");
    if (listed != UINT64_MAX && listed != (uint64_t)count) goto invalid;
    for (int k = 0, el = arr + 1; k < count; ++k, el = mj_skip(d, el)) {
        uint64_t pid = mgs_field(d, el, "pid"), priv = mgs_field(d, el, "private");
        uint64_t cap = mgs_field(d, el, "cap"), start = mgs_field(d, el, "start_ns");
        uint64_t prot = mgs_field(d, el, "protected"), leak = mgs_field(d, el, "leak");
        char name[MG_NAME], cls[16], reason[16];
        if (!pid || pid > INT_MAX || priv > o.total || cap == UINT64_MAX || prot > 1 || leak > 1 ||
            !mj_str(d, mj_get(d, el, "name"), name, sizeof name) || !name[0] ||
            !mj_str(d, mj_get(d, el, "class"), cls, sizeof cls) ||
            !mj_str(d, mj_get(d, el, "cap_reason"), reason, sizeof reason)) goto invalid;
        int cl = !strcmp(cls, "critical") ? MG_CRITICAL : !strcmp(cls, "normal") ? MG_NORMAL :
                 !strcmp(cls, "background") ? MG_BACKGROUND : MG_UNMANAGED;
        if (prot || cl == MG_UNMANAGED) continue;
        if (!start || start == UINT64_MAX) goto invalid;
        int i;
        for (i = 0; i < s->n && s->procs[i].pid != (int)pid; ++i) {}
        if (i == s->n) { if (s->n == MGS_PROCS) goto invalid; memset(&s->procs[s->n++], 0, sizeof s->procs[0]); }
        mgs_proc *p = &s->procs[i];
        if (p->seen == o.t) goto invalid; /* duplicate managed PID */
        if (p->start != start || p->cls != cl || strcmp(p->name, name)) memset(p, 0, sizeof *p);
        p->pid = (int)pid; p->start = start; p->cls = cl; p->cap = cap; p->leak = (int)leak;
        p->remote = !strcmp(reason, "remote"); p->seen = o.t;
        memcpy(p->name, name, sizeof name);
        while (p->n && o.t - mgs_at(p, 0)->t > 60000000000ull) p->n--;
        p->history[p->head] = (mgs_point){o.t, priv};
        p->head = (p->head + 1) % MGS_HISTORY;
        if (p->n < MGS_HISTORY) p->n++;
    }
    for (int i = 0; i < s->n; ) {
        if (s->procs[i].seen != o.t) s->procs[i] = s->procs[--s->n]; else i++;
    }
    s->obs = o; s->received_ms = mgu_now_ms();
    if (!s->first_t) s->first_t = o.t;
    if (s->samples < 6) s->samples++;
    return 1;
invalid:
    memset(s, 0, sizeof *s);
    return 0;
}

/* Sustained least-squares growth over 10 s; a one-off cache fill is not a leak. */
static inline double mgs_slope(const mgs_proc *p, int end) {
    int first = 0;
    uint64_t finish = mgs_at(p, end)->t;
    while (first < end && finish - mgs_at(p, first)->t > 10000000000ull) first++;
    if (end - first < 2) return 0;
    uint64_t t0 = mgs_at(p, first)->t, span = finish - t0;
    double edges[4] = {(double)mgs_at(p, first)->bytes, 0, 0, (double)mgs_at(p, end)->bytes};
    for (int k = 1; k < 3; ++k) {
        edges[k] = edges[0];
        for (int i = first; i <= end && mgs_at(p, i)->t <= t0 + span * k / 3; ++i) edges[k] = (double)mgs_at(p, i)->bytes;
    }
    double growth = edges[3] - edges[0];
    for (int k = 0; k < 3; ++k) if (growth > 0 && edges[k+1] - edges[k] < growth / 6) return 0;
    double mt = 0, my = 0, xx = 0, xy = 0, n = end - first + 1;
    for (int i = first; i <= end; ++i) { mt += (mgs_at(p, i)->t - t0) / 1e9; my += mgs_at(p, i)->bytes; }
    mt /= n; my /= n;
    for (int i = first; i <= end; ++i) {
        double x = (mgs_at(p, i)->t - t0) / 1e9 - mt;
        xx += x*x; xy += x * ((double)mgs_at(p, i)->bytes - my);
    }
    return xx > 0 ? fmax(0, xy / xx) : 0;
}
static inline mgs_model mgs_fit(const mgs_proc *p) {
    mgs_model m = {.pid=p->pid, .cls=p->cls, .start=p->start, .cap=p->cap, .remote=p->remote};
    memcpy(m.name, p->name, sizeof m.name);
    m.current = (double)mgs_at(p, p->n - 1)->bytes;
    int end = p->n - 1;
    for (int i = 0; i < p->n; ++i) m.peak = fmax(m.peak, (double)mgs_at(p, i)->bytes);
    if (m.cap && m.current >= (double)m.cap - 2.0 * MG_MIB)
        for (int i = 0; i < p->n; ++i) if ((double)mgs_at(p, i)->bytes >= (double)m.cap - 2.0 * MG_MIB) { end = i; break; }
    m.slope = mgs_slope(p, end);
    m.freezable = m.cls == MG_BACKGROUND && !m.cap && !p->leak && m.slope > MG_MIB;
    return m;
}
static inline double mgs_want(const mgs_model *m, int second) {
    double ramp = m->current + m->slope * second;
    return m->peak - m->current > 32.0 * MG_MIB ? fmax(ramp, m->peak) : ramp;
}
static inline uint64_t mgs_cap_for(const mgs_plan *p, const mgs_model *m) {
    for (int i = 0; i < p->ncap; ++i) if (p->caps[i].pid == m->pid) return p->caps[i].cap;
    return m->cap;
}
static inline int mgs_valid(const mgs_observation *o, const mgs_model *m, int n, const mgs_plan *p) {
    for (int k = 0; k < 2; ++k) if (p->tier[k] < o->bounds[k][0] || p->tier[k] > o->bounds[k][1]) return 0;
    if (p->ncap < 0 || p->ncap > MGS_CAPS) return 0;
    for (int k = 0; k < p->ncap; ++k) {
        int i;
        for (i = 0; i < n && m[i].pid != p->caps[k].pid; ++i) {}
        uint64_t c = p->caps[k].cap;
        if (i == n || (m[i].cls != MG_NORMAL && m[i].cls != MG_BACKGROUND) || (m[i].cap && !m[i].remote) ||
            c > o->total || (c && ((double)c < m[i].current || c < o->cap_min || c < 4 * MG_MIB))) return 0;
        /* A flat process at its cap has censored demand: never interpret it as idle. */
        if (!c && m[i].cap && m[i].current >= (double)m[i].cap - 2.0 * MG_MIB) return 0;
        for (int j = 0; j < k; ++j) if (p->caps[j].pid == p->caps[k].pid) return 0;
    }
    return 1;
}

/* Same per-second simulation and weights as Rust. Sort once per search; update
 * the held total incrementally rather than summing all processes per allocation. */
static inline mgs_score mgs_simulate(const mgs_observation *o, const mgs_model *m, int n,
                                     const int *order, const mgs_plan *p) {
    double held[MGS_PROCS], total_held = 0, shortfall = 0;
    mgs_score r = {.min_free=(double)o->free};
    int changes = (p->tier[0] != o->tier[0]) + (p->tier[1] != o->tier[1]);
    for (int i = 0; i < n; ++i) { held[i] = m[i].current; total_held += held[i]; if (mgs_cap_for(p, &m[i]) != m[i].cap) changes++; }
    double other = fmax(0, (double)(o->total - o->free) - total_held);
    for (int t = 1; t <= MGS_HORIZON; ++t) {
        for (int j = 0; j < n; ++j) {
            int i = order[j], cls = m[i].cls;
            double want = mgs_want(&m[i], t), old = held[i];
            uint64_t cap = mgs_cap_for(p, &m[i]);
            /* Existing rule caps may already be below held memory; RLIMIT_DATA
             * prevents growth but does not release those allocations. */
            double demand = cap ? fmax(m[i].current, fmin(want, (double)cap)) : want;
            r.budget[cls] += fmax(0, want - demand) / MG_MIB;
            if (demand <= old) held[i] = demand;
            else {
                double limit = cls == MG_CRITICAL ? (double)o->total : (double)p->tier[cls-1] * o->total / 1000.0;
                held[i] += fmin(demand - old, fmax(0, limit - other - total_held));
                r.deficit[cls] += (demand - held[i]) / MG_MIB;
            }
            total_held += held[i] - old;
        }
        double freeb = o->total - other - total_held;
        r.min_free = fmin(r.min_free, freeb);
        shortfall += fmax(0, (o->reserve - freeb) / MG_MIB);
    }
    unsigned slack = 0;
    for (int k = 0; k < 2; ++k) if (o->bounds[k][1] > p->tier[k]) slack += o->bounds[k][1] - p->tier[k];
    r.cost = 1000*r.deficit[0] + 10*r.deficit[1] + r.deficit[2] +
             0.25*(1000*r.budget[0] + 10*r.budget[1] + r.budget[2]) + 50*shortfall + 2*changes + 0.05*slack;
    return r;
}
static inline int mgs_grid(const unsigned bounds[2], unsigned cur, unsigned step, unsigned *v) {
    int n = 0;
    for (unsigned x = bounds[0]; x <= bounds[1]; x += step) v[n++] = x;
    if (v[n-1] != bounds[1]) v[n++] = bounds[1];
    int found = 0;
    for (int i = 0; i < n; ++i) if (v[i] == cur) found = 1;
    if (!found) v[n++] = cur;
    return n;
}
static inline mgs_result mgs_optimize(const mgs_observation *o, const mgs_model *m, int n, uint64_t deadline_ms) {
    mgs_result out = {0};
    int order[MGS_PROCS], freeze[MGS_CAPS], nf = 0;
    for (int i = 0; i < n; ++i) {
        order[i] = i;
        for (int j = i; j > 0; --j) {
            int a = order[j-1], b = order[j];
            if (m[a].cls < m[b].cls || (m[a].cls == m[b].cls && strcmp(m[a].name, m[b].name) <= 0)) break;
            order[j-1] = b; order[j] = a;
        }
        if (m[i].freezable && nf < MGS_CAPS) freeze[nf++] = i;
    }
    memcpy(out.current.tier, o->tier, sizeof o->tier);
    out.best = out.current;
    out.before = out.after = mgs_simulate(o, m, n, order, &out.current);
    unsigned tn[43], tb[23];
    int nn = mgs_grid(o->bounds[0], o->tier[0], 25, tn), nb = mgs_grid(o->bounds[1], o->tier[1], 50, tb);
    for (int a = 0; a < nn; ++a) for (int b = 0; b < nb; ++b) for (int mask = 0; mask < (1 << nf); ++mask) {
        if (deadline_ms && mgu_now_ms() >= deadline_ms) { out.timed_out = 1; return out; }
        mgs_plan p = {.tier={tn[a], tb[b]}};
        for (int k = 0; k < nf; ++k) if (mask & (1 << k)) {
            const mgs_model *q = &m[freeze[k]];
            p.caps[p.ncap++] = (mgs_cap){q->pid, (uint64_t)(q->current + MG_MIB)};
        }
        if (!mgs_valid(o, m, n, &p)) continue;
        mgs_score score = mgs_simulate(o, m, n, order, &p);
        out.candidates++;
        if (score.cost + 1e-9 < out.after.cost) { out.best = p; out.after = score; }
    }
    return out;
}
static inline int mgs_improves(const mgs_result *r) {
    double gain = r->before.cost - r->after.cost;
    return !r->timed_out && isfinite(gain) && gain >= 10 && gain >= 0.05*r->before.cost &&
           r->after.deficit[MG_CRITICAL] <= r->before.deficit[MG_CRITICAL] + 1e-9;
}

#endif
