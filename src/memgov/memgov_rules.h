/*
 * memgov_rules.h - learned rules: a small, bounded, typed rule language that memgov evaluates on its
 * tick. Portable C99 with no QNX calls: the same compiler and evaluator run in memgov (target), in
 * memgov-agent, in memgov-supervisor (target or host, for verification and replay) and in the host
 * unit tests (tests/memgov_rules_test.c).
 *
 * Rules are data, never code. Whoever writes them (an operator, the deterministic miner, an AI
 * model), they can only combine the conditions and actions below, with bounded sizes:
 *
 *   rule <id> v<version> <shadow|active|disabled> <operator|miner|ai>
 *        when <cond> [and <cond>]... then <action> [cooldown <seconds>]
 *
 * Conditions (sizes in MiB, times in ms, at most MGR_MAX_CONDS per rule):
 *   started(<glob>,<ms>)          a process matching glob got its name (create or exec) in the last ms
 *   running(<glob>)               a process matching glob exists
 *   private(<glob>) > <MiB>       private memory, summed over the processes that match, is above
 *   growth(<glob>,<ms>) > <MiB>   their summed growth over the window is above
 *   free_pct < <pct>              free RAM, % of total (also free_pct > <pct>)
 *   level >= low|critical         memgov's pressure level
 * Actions (one per rule; only what memgov already does, never on critical, protected or unmanaged
 * processes, never anything irreversible):
 *   note                          observe only: record that the rule fired (an early warning)
 *   reclaim(<glob>,<MiB>)         ask cooperative processes matching glob to release memory they
 *                                 declared reclaimable (verified credit; a donor may refuse)
 *   freeze(<glob>)                cap matching normal/background processes at their current usage;
 *                                 memgov's standard unfreeze policy releases them later
 *
 * A rule in shadow mode is evaluated and reported ("would fire") but does nothing. A rule may only
 * become active on a target where it was first observed in shadow and fired at least once there
 * (mgr_activation_ok); a ruleset loaded from the target's own file at boot is trusted as promoted.
 * Evaluation cost is O(rules x conditions x processes) bit tests: the globs are matched once per
 * process name (mgr_mask_for), not on every tick.
 */
#ifndef MEMGOV_RULES_H
#define MEMGOV_RULES_H

#include "memgov_policy.h"
#include "memgov_state.h"           /* mg_crc32 */

#define MGR_MAX_RULES  32
#define MGR_MAX_CONDS  4
#define MGR_MAX_GLOBS  64
#define MGR_ID         24
#define MGR_LINE       320
#define MGR_TEXT_MAX   10240

enum { MGR_C_STARTED, MGR_C_RUNNING, MGR_C_PRIVATE, MGR_C_GROWTH, MGR_C_FREE_LT, MGR_C_FREE_GT, MGR_C_LEVEL };
enum { MGR_A_NOTE, MGR_A_RECLAIM, MGR_A_FREEZE };
enum { MGR_SHADOW, MGR_ACTIVE, MGR_DISABLED };
enum { MGR_O_OPERATOR, MGR_O_MINER, MGR_O_AI };

static const char *const mgr_mode_names[3] __attribute__((unused)) = { "shadow", "active", "disabled" };
static const char *const mgr_origin_names[3] __attribute__((unused)) = { "operator", "miner", "ai" };
static const char *const mgr_act_names[3] __attribute__((unused)) = { "note", "reclaim", "freeze" };

typedef struct {
    uint8_t kind, glob;
    uint32_t ms;                    /* window (started, growth) */
    uint32_t value;                 /* MiB (private, growth), pct (free), level (level) */
} mgr_cond;

typedef struct {
    uint8_t kind, glob;
    uint32_t mib;                   /* reclaim size */
} mgr_act;

typedef struct {
    char id[MGR_ID];
    uint32_t version;
    uint8_t mode, origin, ncond;
    mgr_cond cond[MGR_MAX_CONDS];
    mgr_act act;
    uint32_t cooldown_s;
    uint32_t hash;                  /* CRC-32 of the canonical text without the mode: its identity */
    /* runtime state, not part of the text */
    uint64_t last_fire_ns;
    uint32_t evals, fires, shadow_fires, demotions, zero_credit;
    uint64_t recent[4];             /* times of the last fires (flap detection) */
} mgr_rule;

typedef struct {
    uint32_t version;               /* set version: grows with every deployment */
    int nrules, nglobs;
    char globs[MGR_MAX_GLOBS][MG_NAME];
    mgr_rule r[MGR_MAX_RULES];
} mgr_set;

typedef struct {
    uint64_t named_ns;              /* when the process got its current name (0: before memgov started) */
    uint64_t mask;                  /* bit g: globs[g] matches its name */
} mgr_procx;

typedef struct {
    int rule;                       /* index in the set */
    int shadow;                     /* 1: would fire (shadow mode), nothing is done */
} mgr_fire;

static inline void mgr_set_init(mgr_set *s) { memset(s, 0, sizeof *s); }

/* ---------- parsing ---------- */

typedef struct { const char *p; char *err; size_t errn; int bad; } mgr_cur;

static inline void mgr_fail(mgr_cur *c, const char *what) {
    if (!c->bad) snprintf(c->err, c->errn, "%s near \"%.24s\"", what, c->p);
    c->bad = 1;
}

static inline void mgr_ws(mgr_cur *c) { while (*c->p == ' ' || *c->p == '\t') c->p++; }

static inline int mgr_lit(mgr_cur *c, const char *s) {
    mgr_ws(c);
    size_t n = strlen(s);
    if (strncmp(c->p, s, n) != 0) return 0;
    char next = c->p[n];
    /* words must end at a word boundary; punctuation literals need not */
    if (((s[n - 1] >= 'a' && s[n - 1] <= 'z') || (s[n - 1] >= '0' && s[n - 1] <= '9')) &&
        ((next >= 'a' && next <= 'z') || (next >= 'A' && next <= 'Z') || (next >= '0' && next <= '9') || next == '_')) return 0;
    c->p += n;
    return 1;
}

static inline void mgr_need(mgr_cur *c, const char *s) { if (!c->bad && !mgr_lit(c, s)) { char m[48]; snprintf(m, sizeof m, "expected '%s'", s); mgr_fail(c, m); } }

static inline int mgr_word(mgr_cur *c, char *out, size_t n, const char *extra) {
    mgr_ws(c);
    size_t k = 0;
    while (*c->p && ((*c->p >= 'a' && *c->p <= 'z') || (*c->p >= 'A' && *c->p <= 'Z') || (*c->p >= '0' && *c->p <= '9') || strchr(extra, *c->p))) {
        if (k + 1 >= n) { mgr_fail(c, "token too long"); return 0; }
        out[k++] = *c->p++;
    }
    out[k] = 0;
    return k > 0;
}

static inline uint32_t mgr_num(mgr_cur *c, uint32_t lo, uint32_t hi, const char *what) {
    mgr_ws(c);
    uint64_t v = 0;
    int digits = 0;
    while (*c->p >= '0' && *c->p <= '9') { v = v * 10 + (uint64_t)(*c->p++ - '0'); if (++digits > 10) break; }
    if (!digits || v < lo || v > hi) {
        char m[96];
        snprintf(m, sizeof m, "%s must be a number in %u..%u", what, lo, hi);
        mgr_fail(c, m);
        return lo;
    }
    return (uint32_t)v;
}

/* Interns a glob in the set's table; returns its index or -1 (table full). */
static inline int mgr_glob_index(mgr_set *s, const char *g) {
    for (int i = 0; i < s->nglobs; ++i) if (strcmp(s->globs[i], g) == 0) return i;
    if (s->nglobs >= MGR_MAX_GLOBS) return -1;
    snprintf(s->globs[s->nglobs], MG_NAME, "%s", g);
    return s->nglobs++;
}

static inline int mgr_only_wildcards(const char *g) {
    for (; *g; ++g) if (*g != '*' && *g != '?') return 0;
    return 1;
}

static inline int mgr_glob_arg(mgr_cur *c, mgr_set *s, int target) {
    char g[MG_NAME];
    if (!mgr_word(c, g, sizeof g, "_.-*?+")) { mgr_fail(c, "expected a process name pattern"); return 0; }
    if (target && mgr_only_wildcards(g)) { mgr_fail(c, "an action target must name processes, not only wildcards"); return 0; }
    int i = mgr_glob_index(s, g);
    if (i < 0) { mgr_fail(c, "too many distinct patterns in the ruleset"); return 0; }
    return i;
}

static inline void mgr_cond_parse(mgr_cur *c, mgr_set *s, mgr_cond *d) {
    memset(d, 0, sizeof *d);
    if (mgr_lit(c, "started")) {
        d->kind = MGR_C_STARTED;
        mgr_need(c, "("); d->glob = (uint8_t)mgr_glob_arg(c, s, 0); mgr_need(c, ","); d->ms = mgr_num(c, 100, 600000, "window ms"); mgr_need(c, ")");
    } else if (mgr_lit(c, "running")) {
        d->kind = MGR_C_RUNNING;
        mgr_need(c, "("); d->glob = (uint8_t)mgr_glob_arg(c, s, 0); mgr_need(c, ")");
    } else if (mgr_lit(c, "private")) {
        d->kind = MGR_C_PRIVATE;
        mgr_need(c, "("); d->glob = (uint8_t)mgr_glob_arg(c, s, 0); mgr_need(c, ")"); mgr_need(c, ">"); d->value = mgr_num(c, 1, 1048576, "MiB");
    } else if (mgr_lit(c, "growth")) {
        d->kind = MGR_C_GROWTH;
        mgr_need(c, "("); d->glob = (uint8_t)mgr_glob_arg(c, s, 0); mgr_need(c, ","); d->ms = mgr_num(c, 500, 600000, "window ms"); mgr_need(c, ")");
        mgr_need(c, ">"); d->value = mgr_num(c, 1, 1048576, "MiB");
    } else if (mgr_lit(c, "free_pct")) {
        if (mgr_lit(c, "<")) d->kind = MGR_C_FREE_LT;
        else if (mgr_lit(c, ">")) d->kind = MGR_C_FREE_GT;
        else { mgr_fail(c, "expected < or > after free_pct"); return; }
        d->value = mgr_num(c, 1, 99, "percent");
    } else if (mgr_lit(c, "level")) {
        d->kind = MGR_C_LEVEL;
        mgr_need(c, ">=");
        if (mgr_lit(c, "low")) d->value = MG_LOW;
        else if (mgr_lit(c, "critical")) d->value = MG_CRIT;
        else mgr_fail(c, "expected low or critical");
    } else mgr_fail(c, "unknown condition");
}

static inline void mgr_act_parse(mgr_cur *c, mgr_set *s, mgr_act *a) {
    memset(a, 0, sizeof *a);
    if (mgr_lit(c, "note")) a->kind = MGR_A_NOTE;
    else if (mgr_lit(c, "reclaim")) {
        a->kind = MGR_A_RECLAIM;
        mgr_need(c, "("); a->glob = (uint8_t)mgr_glob_arg(c, s, 1); mgr_need(c, ","); a->mib = mgr_num(c, 1, 65536, "MiB"); mgr_need(c, ")");
    } else if (mgr_lit(c, "freeze")) {
        a->kind = MGR_A_FREEZE;
        mgr_need(c, "("); a->glob = (uint8_t)mgr_glob_arg(c, s, 1); mgr_need(c, ")");
    } else mgr_fail(c, "unknown action (note, reclaim, freeze)");
}

static inline size_t mgr_format_rule(const mgr_set *s, const mgr_rule *r, char *buf, size_t n, int with_mode);

/* Parses one "rule ..." line into *r, interning its patterns in s (r is not added to s). Returns 1, or
 * 0 with err set. */
static inline int mgr_parse_rule(mgr_set *s, const char *line, mgr_rule *r, char *err, size_t errn) {
    mgr_cur c = { line, err, errn, 0 };
    memset(r, 0, sizeof *r);
    if (strlen(line) >= MGR_LINE) { snprintf(err, errn, "rule longer than %d characters", MGR_LINE - 1); return 0; }
    mgr_need(&c, "rule");
    if (!c.bad && !mgr_word(&c, r->id, sizeof r->id, "_.-")) mgr_fail(&c, "expected a rule id ([A-Za-z0-9_.-], at most 23)");
    mgr_ws(&c);
    if (!c.bad && *c.p == 'v') { c.p++; r->version = mgr_num(&c, 1, 1000000, "version"); } else mgr_fail(&c, "expected v<version>");
    char w[16];
    if (!c.bad) {
        if (!mgr_word(&c, w, sizeof w, "")) mgr_fail(&c, "expected a mode");
        else if (!strcmp(w, "shadow")) r->mode = MGR_SHADOW;
        else if (!strcmp(w, "active")) r->mode = MGR_ACTIVE;
        else if (!strcmp(w, "disabled")) r->mode = MGR_DISABLED;
        else mgr_fail(&c, "mode must be shadow, active or disabled");
    }
    if (!c.bad) {
        if (!mgr_word(&c, w, sizeof w, "")) mgr_fail(&c, "expected an origin");
        else if (!strcmp(w, "operator")) r->origin = MGR_O_OPERATOR;
        else if (!strcmp(w, "miner")) r->origin = MGR_O_MINER;
        else if (!strcmp(w, "ai")) r->origin = MGR_O_AI;
        else mgr_fail(&c, "origin must be operator, miner or ai");
    }
    mgr_need(&c, "when");
    while (!c.bad) {
        if (r->ncond >= MGR_MAX_CONDS) { mgr_fail(&c, "too many conditions"); break; }
        mgr_cond_parse(&c, s, &r->cond[r->ncond++]);
        if (!mgr_lit(&c, "and")) break;
    }
    mgr_need(&c, "then");
    if (!c.bad) mgr_act_parse(&c, s, &r->act);
    r->cooldown_s = 30;
    if (!c.bad && mgr_lit(&c, "cooldown")) r->cooldown_s = mgr_num(&c, 5, 3600, "cooldown seconds");
    mgr_ws(&c);
    if (!c.bad && *c.p && *c.p != '\r' && *c.p != '\n') mgr_fail(&c, "unexpected text");
    if (c.bad) return 0;
    char canon[MGR_LINE];
    size_t len = mgr_format_rule(s, r, canon, sizeof canon, 0);
    r->hash = mg_crc32(canon, len);
    return 1;
}

/* ---------- canonical text ---------- */

static inline size_t mgr_format_cond(const mgr_set *s, const mgr_cond *d, char *buf, size_t n) {
    const char *g = s->globs[d->glob];
    switch (d->kind) {
    case MGR_C_STARTED: return (size_t)snprintf(buf, n, "started(%s,%u)", g, d->ms);
    case MGR_C_RUNNING: return (size_t)snprintf(buf, n, "running(%s)", g);
    case MGR_C_PRIVATE: return (size_t)snprintf(buf, n, "private(%s) > %u", g, d->value);
    case MGR_C_GROWTH:  return (size_t)snprintf(buf, n, "growth(%s,%u) > %u", g, d->ms, d->value);
    case MGR_C_FREE_LT: return (size_t)snprintf(buf, n, "free_pct < %u", d->value);
    case MGR_C_FREE_GT: return (size_t)snprintf(buf, n, "free_pct > %u", d->value);
    default:            return (size_t)snprintf(buf, n, "level >= %s", d->value == MG_CRIT ? "critical" : "low");
    }
}

/* One rule as canonical text. with_mode 0 leaves the mode out (identity across promotion). */
static inline size_t mgr_format_rule(const mgr_set *s, const mgr_rule *r, char *buf, size_t n, int with_mode) {
    size_t k = (size_t)snprintf(buf, n, "rule %s v%u %s %s when ", r->id, r->version, with_mode ? mgr_mode_names[r->mode] : "-",
                                mgr_origin_names[r->origin]);
    for (int i = 0; i < r->ncond && k < n; ++i) {
        if (i) k += (size_t)snprintf(buf + k, n - k, " and ");
        if (k < n) k += mgr_format_cond(s, &r->cond[i], buf + k, n - k);
    }
    if (k < n) {
        if (r->act.kind == MGR_A_RECLAIM) k += (size_t)snprintf(buf + k, n - k, " then reclaim(%s,%u)", s->globs[r->act.glob], r->act.mib);
        else if (r->act.kind == MGR_A_FREEZE) k += (size_t)snprintf(buf + k, n - k, " then freeze(%s)", s->globs[r->act.glob]);
        else k += (size_t)snprintf(buf + k, n - k, " then note");
    }
    if (k < n) k += (size_t)snprintf(buf + k, n - k, " cooldown %u", r->cooldown_s);
    return k < n ? k : n - 1;
}

/* Whole set: header, rules, and a CRC-32 line over everything before it. Returns the length, 0 if
 * it does not fit. */
static inline size_t mgr_format_set(const mgr_set *s, char *buf, size_t n) {
    size_t k = (size_t)snprintf(buf, n, "# memgov ruleset (memgov_rules.h)\nset %u\n", s->version);
    for (int i = 0; i < s->nrules && k < n; ++i) {
        k += mgr_format_rule(s, &s->r[i], buf + k, n - k, 1);
        if (k < n) buf[k++] = '\n';
    }
    if (k + 20 >= n) return 0;
    uint32_t crc = mg_crc32(buf, k);
    k += (size_t)snprintf(buf + k, n - k, "crc32 %08x\n", crc);
    return k < n ? k : 0;
}

/* Parses a whole ruleset text: "set <version>", "rule ..." lines, '#' comments, and an optional final
 * "crc32 <hex>" line over every byte before it (required when require_crc). Rule ids must be unique.
 * On failure *out is left empty and err says which line failed. */
static inline int mgr_parse_set(mgr_set *out, const char *text, int require_crc, char *err, size_t errn) {
    static mgr_set s;               /* large: keep it off small stacks (single-threaded callers) */
    mgr_set_init(&s);
    mgr_set_init(out);
    size_t total = strlen(text);
    if (total > MGR_TEXT_MAX) { snprintf(err, errn, "ruleset larger than %d bytes", MGR_TEXT_MAX); return 0; }
    const char *p = text;
    int lineno = 0, crc_seen = 0;
    while (*p) {
        const char *start = p;
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        p = nl ? nl + 1 : p + len;
        lineno++;
        char line[MGR_LINE + 2];
        if (len > MGR_LINE) { snprintf(err, errn, "line %d: too long", lineno); return 0; }
        memcpy(line, start, len);
        line[len] = 0;
        while (len && (line[len - 1] == '\r' || line[len - 1] == ' ')) line[--len] = 0;
        const char *q = line;
        while (*q == ' ' || *q == '\t') q++;
        if (crc_seen && *q) { snprintf(err, errn, "line %d: text after the crc32 line", lineno); return 0; }
        if (!*q || *q == '#') continue;
        if (!strncmp(q, "crc32 ", 6)) {
            unsigned long want = strtoul(q + 6, NULL, 16);
            uint32_t got = mg_crc32(text, (size_t)(start - text));
            if ((uint32_t)want != got) { snprintf(err, errn, "crc32 mismatch: file says %08lx, content is %08x", want, got); return 0; }
            crc_seen = 1;
            continue;
        }
        if (!strncmp(q, "set ", 4)) {
            char *end;
            unsigned long v = strtoul(q + 4, &end, 10);
            if (*end || v > 1000000000ul) { snprintf(err, errn, "line %d: bad set version", lineno); return 0; }
            s.version = (uint32_t)v;
            continue;
        }
        if (s.nrules >= MGR_MAX_RULES) { snprintf(err, errn, "more than %d rules", MGR_MAX_RULES); return 0; }
        char e[160];
        mgr_rule r;
        if (!mgr_parse_rule(&s, q, &r, e, sizeof e)) { snprintf(err, errn, "line %d: %s", lineno, e); return 0; }
        for (int i = 0; i < s.nrules; ++i)
            if (!strcmp(s.r[i].id, r.id)) { snprintf(err, errn, "line %d: duplicate rule id %s", lineno, r.id); return 0; }
        s.r[s.nrules++] = r;
    }
    if (require_crc && !crc_seen) { snprintf(err, errn, "missing crc32 line"); return 0; }
    *out = s;
    return 1;
}

/* ---------- evaluation ---------- */

static inline uint64_t mgr_mask_for(const mgr_set *s, const char *name) {
    uint64_t m = 0;
    for (int g = 0; g < s->nglobs; ++g) if (mg_glob(s->globs[g], name)) m |= 1ull << g;
    return m;
}

/* Growth of one process over the last ms: now minus the oldest kept sample inside the window. */
static inline int64_t mgr_growth_of(const mg_proc *p, uint64_t now, uint64_t ms) {
    if (!p->hist_n) return 0;
    uint64_t from = now > ms * MG_MS ? now - ms * MG_MS : 0, t = 0;
    for (int i = 0; i < p->hist_n; ++i) {
        uint64_t v = mg_hist_at(p, i, &t);
        if (t >= from) return (int64_t)p->priv - (int64_t)v;
    }
    return 0;
}

static inline int mgr_cond_true(const mgr_set *s, const mgr_cond *d, const mg_state *st, const mg_proc *procs, const mgr_procx *x, int n,
                                uint64_t now) {
    (void)s;
    uint64_t bit = 1ull << d->glob;
    switch (d->kind) {
    case MGR_C_FREE_LT: return st->total && st->free * 100 < (uint64_t)d->value * st->total;
    case MGR_C_FREE_GT: return st->total && st->free * 100 > (uint64_t)d->value * st->total;
    case MGR_C_LEVEL:   return st->level >= (int)d->value;
    default: break;
    }
    uint64_t sum = 0;
    int64_t grow = 0;
    for (int i = 0; i < n; ++i) {
        if (!(x[i].mask & bit) || procs[i].terminated) continue;
        switch (d->kind) {
        case MGR_C_RUNNING: return 1;
        case MGR_C_STARTED: if (x[i].named_ns && now >= x[i].named_ns && now - x[i].named_ns <= (uint64_t)d->ms * MG_MS) return 1; break;
        case MGR_C_PRIVATE: sum += procs[i].priv; break;
        case MGR_C_GROWTH:  grow += mgr_growth_of(&procs[i], now, d->ms); break;
        default: break;
        }
    }
    if (d->kind == MGR_C_PRIVATE) return sum > (uint64_t)d->value * MG_MIB;
    if (d->kind == MGR_C_GROWTH) return grow > (int64_t)((uint64_t)d->value * MG_MIB);
    return 0;
}

/* Evaluates every enabled rule; writes the rules that fire (or would fire, in shadow) to out. A rule
 * fires when all its conditions hold and its cooldown has passed since it last fired. */
static inline int mgr_eval(mgr_set *s, const mg_state *st, const mg_proc *procs, const mgr_procx *x, int n, uint64_t now, mgr_fire *out, int max) {
    int k = 0;
    for (int i = 0; i < s->nrules; ++i) {
        mgr_rule *r = &s->r[i];
        if (r->mode == MGR_DISABLED) continue;
        r->evals++;
        int ok = 1;
        for (int c = 0; c < r->ncond && ok; ++c) ok = mgr_cond_true(s, &r->cond[c], st, procs, x, n, now);
        if (!ok) continue;
        if (r->last_fire_ns && now - r->last_fire_ns < (uint64_t)r->cooldown_s * 1000 * MG_MS) continue;
        r->last_fire_ns = now;
        if (r->mode == MGR_ACTIVE) r->fires++; else r->shadow_fires++;
        if (k < max) { out[k].rule = i; out[k].shadow = r->mode != MGR_ACTIVE; k++; }
    }
    return k;
}

/* Processes an action may touch: managed, normal or background, alive. */
static inline int mgr_target_ok(const mg_proc *p) {
    return !p->protected_ && !p->terminated && (p->cls == MG_NORMAL || p->cls == MG_BACKGROUND);
}

/* Target-side runtime monitoring. A rule that fired 4 times within 2 minutes (flapping), or whose
 * reclaim got no verified credit 3 times in a row (ineffective), is demoted to shadow. Returns 1 when
 * the rule was just demoted (why says why). */
static inline int mgr_note_fire(mgr_rule *r, uint64_t now, char *why, size_t n) {
    memmove(&r->recent[1], &r->recent[0], sizeof r->recent - sizeof r->recent[0]);
    r->recent[0] = now;
    if (r->mode == MGR_ACTIVE && r->recent[3] && now - r->recent[3] <= 120000 * MG_MS) {
        r->mode = MGR_SHADOW;
        r->demotions++;
        snprintf(why, n, "flapping: fired 4 times in %llu ms", (unsigned long long)((now - r->recent[3]) / MG_MS));
        return 1;
    }
    return 0;
}

static inline int mgr_note_credit(mgr_rule *r, uint64_t credited, char *why, size_t n) {
    r->zero_credit = credited ? 0 : r->zero_credit + 1;
    if (r->mode == MGR_ACTIVE && r->zero_credit >= 3) {
        r->mode = MGR_SHADOW;
        r->demotions++;
        r->zero_credit = 0;
        snprintf(why, n, "ineffective: 3 reclaims in a row released nothing");
        return 1;
    }
    return 0;
}

/* A new set replaces the old one atomically; rules with the same id, version and text keep their
 * counters (and so their shadow history). */
static inline void mgr_adopt_counters(mgr_set *next, const mgr_set *old) {
    for (int i = 0; i < next->nrules; ++i)
        for (int j = 0; j < old->nrules; ++j) {
            const mgr_rule *o = &old->r[j];
            mgr_rule *r = &next->r[i];
            if (strcmp(o->id, r->id) || o->version != r->version || o->hash != r->hash) continue;
            r->last_fire_ns = o->last_fire_ns;
            r->evals = o->evals; r->fires = o->fires; r->shadow_fires = o->shadow_fires;
            r->demotions = o->demotions; r->zero_credit = o->zero_credit;
            memcpy(r->recent, o->recent, sizeof r->recent);
        }
}

/* The target's own promotion guard for a set arriving from a controller: every active rule must be
 * one this target already runs active, or one it ran in shadow (same id, version and text) that fired
 * there at least once, and was not demoted since. */
static inline int mgr_activation_ok(const mgr_set *next, const mgr_set *old, char *err, size_t errn) {
    for (int i = 0; i < next->nrules; ++i) {
        const mgr_rule *r = &next->r[i];
        if (r->mode != MGR_ACTIVE) continue;
        int ok = 0;
        for (int j = 0; j < old->nrules && !ok; ++j) {
            const mgr_rule *o = &old->r[j];
            if (strcmp(o->id, r->id) || o->version != r->version || o->hash != r->hash) continue;
            ok = o->mode == MGR_ACTIVE || (o->mode == MGR_SHADOW && o->shadow_fires >= 1 && !o->demotions);
        }
        if (!ok) {
            snprintf(err, errn, "rule %s v%u cannot be active: it must first run in shadow on this target and fire there", r->id, r->version);
            return 0;
        }
    }
    return 1;
}

#endif
