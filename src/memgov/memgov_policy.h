/*
 * memgov_policy.h - memgov's policy engine. Portable C99 with no QNX calls, so the same code runs
 * in memgov on the target and in the host unit tests (tests/memgov_policy_test.c).
 *
 * The engine turns observations (free RAM, each process's private memory over time) into actions
 * (set a RLIMIT_FREEMEM tier, cap or uncap RLIMIT_DATA, terminate, announce a level). The caller
 * applies them. Guards live here too, so every source of change goes through the same checks.
 */
#ifndef MEMGOV_POLICY_H
#define MEMGOV_POLICY_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MG_MIB        (1024ull * 1024ull)
#define MG_MS         1000000ull           /* ns per ms */
#define MG_NAME       48
#define MG_MAX_RULES  32
#define MG_MAX_PROTECT 48
#define MG_HIST       64                   /* samples kept per process */
#define MG_REASON     120

/* Same values as enum memgov_class / memgov_level in memgov_api.h. */
enum { MG_CRITICAL = 0, MG_NORMAL = 1, MG_BACKGROUND = 2, MG_UNMANAGED = 3, MG_NCLASS = 4 };
enum { MG_OK = 0, MG_LOW = 1, MG_CRIT = 2 };
enum { MG_SRC_DEFAULT = 0, MG_SRC_RULE = 1, MG_SRC_REMOTE = 2 };
enum { MG_ACT_TIER, MG_ACT_CAP, MG_ACT_UNCAP, MG_ACT_TERM, MG_ACT_LEVEL };
enum { MG_CAP_NONE, MG_CAP_LEAK, MG_CAP_PRESSURE, MG_CAP_REMOTE, MG_CAP_BUDGET };

static const char *const mg_class_names[MG_NCLASS] __attribute__((unused)) = { "critical", "normal", "background", "unmanaged" };
static const char *const mg_level_names[3] __attribute__((unused)) = { "ok", "low", "critical" };
static const char *const mg_action_names[5] __attribute__((unused)) = { "tier", "cap", "uncap", "terminate", "level" };
static const char *const mg_cap_reason_names[5] __attribute__((unused)) = { "none", "leak", "pressure", "remote", "budget" };

typedef struct {
    char pattern[MG_NAME];
    int cls;
    int killable;
    uint64_t budget;                /* RLIMIT_DATA budget from the rule, bytes; 0 = none */
} mg_rule;

typedef struct {
    mg_rule rules[MG_MAX_RULES];
    int nrules;
    char protect[MG_MAX_PROTECT][MG_NAME];
    int nprotect;
    int default_class;
    uint32_t tier[MG_NCLASS];       /* RLIMIT_FREEMEM, tenths of a percent; 0 = unlimited */
    uint32_t tier_min[MG_NCLASS];
    uint32_t tier_max[MG_NCLASS];
    uint32_t low_enter_pct, low_exit_pct;      /* % of total RAM free */
    uint32_t crit_enter_pct, crit_exit_pct;
    uint64_t leak_window_ns;
    uint64_t leak_growth;           /* bytes over the window */
    uint64_t cap_headroom;          /* added to current usage when freezing */
    uint64_t cap_min;
    uint64_t kill_after_ns;         /* CRITICAL this long after freezing: terminate one killable */
    uint64_t unfreeze_cooldown_ns;
    uint64_t remote_cooldown_ns;    /* per process */
    uint32_t remote_rate_per_s;     /* all remote changes together */
    int control_uid;                /* besides root, who may send SET requests (-1 = nobody) */
    uint32_t grant_reserve_pct;     /* grants never take free RAM below this % of total */
    uint32_t grant_max_pct;         /* largest single grant, % of total */
} mg_config;

typedef struct {
    int pid;
    char name[MG_NAME];
    int cls, src, killable, protected_;
    uint64_t budget;                /* the rule's memory budget, bytes (0 = none) */
    uint64_t grant;                 /* extra bytes granted on top of the budget (admission, reclaim) */
    uint64_t priv;                  /* current private memory, bytes */
    uint64_t hist[MG_HIST], hist_t[MG_HIST];
    int hist_n, hist_head;          /* ring: hist_head is the next slot */
    int tier_set;                   /* a tier has been applied */
    uint32_t tier_applied;
    uint64_t cap;                   /* RLIMIT_DATA cap in force; 0 = none */
    int cap_reason;
    uint64_t cap_ns;
    uint64_t remote_ns;             /* last accepted remote change */
    int leak, terminated;
    int freezes;                    /* pressure freezes so far: each one doubles the unfreeze wait */
} mg_proc;

typedef struct {
    int level;
    uint64_t level_ns;              /* when the current level began */
    uint64_t total, free;
    uint64_t rate_window_ns;        /* start of the current 1 s remote-rate window */
    uint32_t rate_count;
} mg_state;

typedef struct {
    int kind;
    int pid;
    uint64_t old_value, new_value;
    int level;
    char reason[MG_REASON];
} mg_action;

/* ---------- configuration ---------- */

static inline void mg_add_protect(mg_config *c, const char *pattern) {
    if (c->nprotect < MG_MAX_PROTECT && pattern[0]) {
        snprintf(c->protect[c->nprotect], MG_NAME, "%s", pattern);
        c->nprotect++;
    }
}

static inline void mg_config_default(mg_config *c) {
    static const char *const system[] = {
        "procnto*", "memgov*", "sshd*", "io-sock*", "io-pkt*", "devc-*", "devb-*", "devu-*", "devf-*",
        "devs-*", "devnp-*", "slogger*", "pipe", "random", "mqueue", "dumper", "pci-server*", "smmuman",
        "rsrcdbmgr", "fsevmgr", "fs-*", "tinit", "login", "sh", "ksh", "su", "pidin", "memgovctl*", "qconn",
        "dhcpcd*", "mdnsd", "inetd", "syslogd", "devd-*", "io-usb*", "io-audio*", "io-hid*", "screen",
        "spawner*", "launcher*", "plms*", "slm*", "ssh", "scp", "sftp-server"
    };
    memset(c, 0, sizeof *c);
    for (size_t i = 0; i < sizeof system / sizeof system[0]; ++i) mg_add_protect(c, system[i]);
    c->default_class = MG_UNMANAGED;
    c->tier[MG_CRITICAL] = 0;   c->tier_min[MG_CRITICAL] = 0;     c->tier_max[MG_CRITICAL] = 0;
    c->tier[MG_NORMAL] = 900;   c->tier_min[MG_NORMAL] = 850;     c->tier_max[MG_NORMAL] = 950;
    c->tier[MG_BACKGROUND] = 750; c->tier_min[MG_BACKGROUND] = 600; c->tier_max[MG_BACKGROUND] = 850;
    c->low_enter_pct = 25; c->low_exit_pct = 30;
    c->crit_enter_pct = 12; c->crit_exit_pct = 15;
    c->leak_window_ns = 5000 * MG_MS;
    c->leak_growth = 32 * MG_MIB;
    c->cap_headroom = 1 * MG_MIB;
    c->cap_min = 4 * MG_MIB;
    c->kill_after_ns = 3000 * MG_MS;
    c->unfreeze_cooldown_ns = 5000 * MG_MS;
    c->remote_cooldown_ns = 5000 * MG_MS;
    c->remote_rate_per_s = 2;
    c->control_uid = -1;
    c->grant_reserve_pct = 20;
    c->grant_max_pct = 50;
}

static inline int mg_class_from_name(const char *s) {
    for (int i = 0; i < MG_NCLASS; ++i)
        if (strcmp(s, mg_class_names[i]) == 0) return i;
    return -1;
}

static inline int mg_parse_u64(const char *s, uint64_t *out) {
    char *end;
    if (!s[0]) return 0;
    unsigned long long v = strtoull(s, &end, 10);
    if (*end) return 0;
    *out = v;
    return 1;
}

static inline void mg_trim(char *s) {
    size_t n = strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) s[--n] = 0;
    size_t i = 0;
    while (s[i] == ' ' || s[i] == '\t') ++i;
    if (i) memmove(s, s + i, n - i + 1);
}

/* Parses one "key=value" line. Blank lines and '#' comments are accepted. Returns 1 or 0 (err set). */
static inline int mg_config_line(mg_config *c, const char *input, char *err, size_t errn) {
    char line[256];
    snprintf(line, sizeof line, "%s", input);
    char *hash = strchr(line, '#');
    if (hash) *hash = 0;
    mg_trim(line);
    if (!line[0]) return 1;
    char *eq = strchr(line, '=');
    if (!eq) { snprintf(err, errn, "missing '=' in \"%s\"", line); return 0; }
    *eq = 0;
    char *key = line, *val = eq + 1;
    mg_trim(key); mg_trim(val);
    uint64_t n = 0;
    if (strcmp(key, "rule") == 0) {
        /* rule=<pattern>:<class>[:killable][:budget=<MiB>] */
        char *a = strchr(val, ':');
        if (!a || c->nrules >= MG_MAX_RULES) { snprintf(err, errn, "bad rule \"%s\"", val); return 0; }
        *a++ = 0;
        char *flags = strchr(a, ':');
        if (flags) *flags++ = 0;
        int cls = mg_class_from_name(a);
        if (cls < 0 || !val[0]) { snprintf(err, errn, "bad rule class \"%s\"", a); return 0; }
        int killable = 0;
        uint64_t budget = 0;
        while (flags && *flags) {
            char *next = strchr(flags, ':');
            if (next) *next++ = 0;
            uint64_t mib = 0;
            if (strcmp(flags, "killable") == 0) killable = 1;
            else if (strncmp(flags, "budget=", 7) == 0 && mg_parse_u64(flags + 7, &mib) && mib > 0 && mib < 1024 * 1024) budget = mib * MG_MIB;
            else { snprintf(err, errn, "bad rule flag \"%s\"", flags); return 0; }
            flags = next;
        }
        if (budget && (cls == MG_CRITICAL || cls == MG_UNMANAGED)) {
            snprintf(err, errn, "a %s process cannot have a budget", mg_class_names[cls]);
            return 0;
        }
        mg_rule *r = &c->rules[c->nrules++];
        snprintf(r->pattern, MG_NAME, "%s", val);
        r->cls = cls;
        r->killable = killable;
        r->budget = budget;
        return 1;
    }
    if (strcmp(key, "protect") == 0) {
        char *save = val;
        for (char *p = save; ; ) {
            char *comma = strchr(p, ',');
            if (comma) *comma = 0;
            mg_trim(p);
            mg_add_protect(c, p);
            if (!comma) break;
            p = comma + 1;
        }
        return 1;
    }
    if (strcmp(key, "default") == 0) {
        int cls = mg_class_from_name(val);
        if (cls < 0 || cls == MG_CRITICAL) { snprintf(err, errn, "bad default class \"%s\"", val); return 0; }
        c->default_class = cls;
        return 1;
    }
    if (strcmp(key, "control_uid") == 0) { c->control_uid = atoi(val); return 1; }
    if (!mg_parse_u64(val, &n)) { snprintf(err, errn, "bad number for %s: \"%s\"", key, val); return 0; }
    struct { const char *key; uint32_t *u32; uint64_t *u64; uint64_t scale; } map[] = {
        { "tier.normal", &c->tier[MG_NORMAL], NULL, 1 },
        { "tier.background", &c->tier[MG_BACKGROUND], NULL, 1 },
        { "tier_min.normal", &c->tier_min[MG_NORMAL], NULL, 1 },
        { "tier_max.normal", &c->tier_max[MG_NORMAL], NULL, 1 },
        { "tier_min.background", &c->tier_min[MG_BACKGROUND], NULL, 1 },
        { "tier_max.background", &c->tier_max[MG_BACKGROUND], NULL, 1 },
        { "level.low", &c->low_enter_pct, NULL, 1 },
        { "level.low_exit", &c->low_exit_pct, NULL, 1 },
        { "level.critical", &c->crit_enter_pct, NULL, 1 },
        { "level.critical_exit", &c->crit_exit_pct, NULL, 1 },
        { "leak.window_ms", NULL, &c->leak_window_ns, MG_MS },
        { "leak.growth_mib", NULL, &c->leak_growth, MG_MIB },
        { "cap.headroom_mib", NULL, &c->cap_headroom, MG_MIB },
        { "cap.min_mib", NULL, &c->cap_min, MG_MIB },
        { "kill_after_ms", NULL, &c->kill_after_ns, MG_MS },
        { "unfreeze_cooldown_ms", NULL, &c->unfreeze_cooldown_ns, MG_MS },
        { "remote.cooldown_ms", NULL, &c->remote_cooldown_ns, MG_MS },
        { "remote.rate_per_s", &c->remote_rate_per_s, NULL, 1 },
        { "grant.reserve_pct", &c->grant_reserve_pct, NULL, 1 },
        { "grant.max_pct", &c->grant_max_pct, NULL, 1 },
    };
    for (size_t i = 0; i < sizeof map / sizeof map[0]; ++i) {
        if (strcmp(key, map[i].key) != 0) continue;
        if (map[i].u32) *map[i].u32 = (uint32_t)n;
        else *map[i].u64 = n * map[i].scale;
        return 1;
    }
    snprintf(err, errn, "unknown key \"%s\"", key);
    return 0;
}

/* Checks values that would make the engine misbehave. */
static inline int mg_config_validate(const mg_config *c, char *err, size_t errn) {
    for (int k = MG_NORMAL; k <= MG_BACKGROUND; ++k) {
        if (c->tier_min[k] > c->tier_max[k] || c->tier_max[k] > 1000 || c->tier[k] < c->tier_min[k] || c->tier[k] > c->tier_max[k]) {
            snprintf(err, errn, "%s tier %u outside [%u, %u] or above 1000", mg_class_names[k], c->tier[k], c->tier_min[k], c->tier_max[k]);
            return 0;
        }
    }
    if (!(c->crit_enter_pct < c->crit_exit_pct && c->crit_exit_pct <= c->low_enter_pct && c->low_enter_pct < c->low_exit_pct && c->low_exit_pct < 100)) {
        snprintf(err, errn, "levels must satisfy critical < critical_exit <= low < low_exit < 100");
        return 0;
    }
    if (!c->leak_window_ns || !c->leak_growth) { snprintf(err, errn, "leak window and growth must be > 0"); return 0; }
    if (c->grant_reserve_pct >= 100 || !c->grant_max_pct || c->grant_max_pct > 100) { snprintf(err, errn, "grant.reserve_pct must be < 100 and grant.max_pct 1..100"); return 0; }
    return 1;
}

/* ---------- classification ---------- */

/* Shell-style match supporting '*' and '?'. */
static inline int mg_glob(const char *p, const char *s) {
    const char *star = NULL, *retry = NULL;
    while (*s) {
        if (*p == '*') { star = p++; retry = s; }
        else if (*p == '?' || *p == *s) { ++p; ++s; }
        else if (star) { p = star + 1; s = ++retry; }
        else return 0;
    }
    while (*p == '*') ++p;
    return *p == 0;
}

static inline int mg_is_protected(const mg_config *c, const char *name) {
    for (int i = 0; i < c->nprotect; ++i)
        if (mg_glob(c->protect[i], name)) return 1;
    return 0;
}

/* Sets cls/src/killable/protected_ from the rules. Rules win over the protect list. */
static inline void mg_classify(const mg_config *c, mg_proc *p) {
    for (int i = 0; i < c->nrules; ++i) {
        if (mg_glob(c->rules[i].pattern, p->name)) {
            p->cls = c->rules[i].cls;
            p->killable = c->rules[i].killable;
            p->budget = c->rules[i].budget;
            p->src = MG_SRC_RULE;
            p->protected_ = 0;
            return;
        }
    }
    p->protected_ = mg_is_protected(c, p->name);
    p->cls = p->protected_ ? MG_UNMANAGED : c->default_class;
    p->killable = 0;
    p->budget = 0;
    p->src = MG_SRC_DEFAULT;
}

static inline void mg_proc_init(const mg_config *c, mg_proc *p, int pid, const char *name) {
    memset(p, 0, sizeof *p);
    p->pid = pid;
    snprintf(p->name, MG_NAME, "%s", name);
    mg_classify(c, p);
}

/* The ceiling a budgeted process lives under: its rule's budget plus what it was granted (0 = none).
 * A grant only raises a budget; a process without a budget is not capped by one. */
static inline uint64_t mg_budget(const mg_proc *p) { return p->budget ? p->budget + p->grant : 0; }

/* ---------- admission and verified reclaim (memgov.c runs the protocol) ---------- */

/* Verified release: what a process says it freed, never more than its private memory dropped.
 * Neither the acknowledgement nor a free() alone proves that RAM came back. */
static inline uint64_t mg_credit(uint64_t acked, uint64_t before, uint64_t after) {
    uint64_t drop = before > after ? before - after : 0;
    return acked < drop ? acked : drop;
}

/* Room for new grants: free RAM above the reserve, minus what earlier grants promised and is not
 * in use yet (so the same free RAM is never granted twice). Can be negative. */
static inline int64_t mg_headroom(uint64_t free_bytes, uint64_t reserve, uint64_t outstanding) {
    return (int64_t)free_bytes - (int64_t)reserve - (int64_t)outstanding;
}

/* What a request gets: all it wants, or as much as fits if that is still at least its useful
 * minimum, or nothing. */
static inline uint64_t mg_grant_size(int64_t headroom, uint64_t want, uint64_t min) {
    if (headroom <= 0) return 0;
    uint64_t h = (uint64_t)headroom, g = want < h ? want : h;
    return g >= min && g ? g : 0;
}

/* RLIMIT_FREEMEM value this process should have (0 = unlimited). */
static inline uint32_t mg_effective_tier(const mg_config *c, const mg_proc *p) {
    return (p->cls == MG_NORMAL || p->cls == MG_BACKGROUND) ? c->tier[p->cls] : 0;
}

/* ---------- observation ---------- */

static inline void mg_hist_push(mg_proc *p, uint64_t t_ns, uint64_t bytes) {
    p->priv = bytes;
    p->hist[p->hist_head] = bytes;
    p->hist_t[p->hist_head] = t_ns;
    p->hist_head = (p->hist_head + 1) % MG_HIST;
    if (p->hist_n < MG_HIST) p->hist_n++;
}

/* i = 0 is the oldest kept sample. */
static inline uint64_t mg_hist_at(const mg_proc *p, int i, uint64_t *t_ns) {
    int idx = (p->hist_head - p->hist_n + i + 2 * MG_HIST) % MG_HIST;
    if (t_ns) *t_ns = p->hist_t[idx];
    return p->hist[idx];
}

/* A leak: over the last window the usage grew by at least leak_growth, never dropped by more than
 * 256 KiB between samples, and grew steadily (each third of the window grew at least half as fast as
 * the window's average). A spike or a one-off jump, however large, is not a leak.
 * Returns the growth in bytes, or 0. *span_ns gets the window actually covered. */
static inline uint64_t mg_leak_growth(const mg_config *c, const mg_proc *p, uint64_t now, uint64_t *span_ns) {
    if (p->hist_n < 4) return 0;
    int first = -1;
    for (int i = 0; i < p->hist_n; ++i) {
        uint64_t t;
        mg_hist_at(p, i, &t);
        if (t + c->leak_window_ns >= now) { first = i; break; }
    }
    if (first < 0) return 0;
    if (first > 0) first--;                         /* include the sample just before the window */
    uint64_t t0, t_last;
    uint64_t v0 = mg_hist_at(p, first, &t0);
    uint64_t v_last = mg_hist_at(p, p->hist_n - 1, &t_last);
    if (t_last <= t0 || t_last - t0 < c->leak_window_ns * 4 / 5 || v_last < v0 + c->leak_growth) return 0;
    uint64_t prev = v0;
    for (int i = first + 1; i < p->hist_n; ++i) {
        uint64_t v = mg_hist_at(p, i, NULL);
        if (v + 256 * 1024 < prev) return 0;
        prev = v;
    }
    /* Sustained growth: each third of the window must grow at least half as fast as the window's
     * average. A step (flat, then a jump) concentrates the growth in one third and fails this. */
    uint64_t growth = v_last - v0;
    uint64_t edge[4] = { v0, v0, v0, v_last };
    for (int k = 1; k <= 2; ++k) {
        uint64_t edge_t = t0 + (t_last - t0) * (uint64_t)k / 3;
        for (int i = first; i < p->hist_n; ++i) {
            uint64_t t;
            uint64_t v = mg_hist_at(p, i, &t);
            if (t <= edge_t) edge[k] = v; else break;
        }
    }
    for (int k = 0; k < 3; ++k)
        if (edge[k + 1] < edge[k] || (edge[k + 1] - edge[k]) * 6 < growth) return 0;
    if (span_ns) *span_ns = t_last - t0;
    return growth;
}

/* Next pressure level, with hysteresis. */
static inline int mg_level_next(const mg_config *c, int level, uint64_t free_bytes, uint64_t total) {
    if (!total) return level;
    uint64_t pct1000 = free_bytes * 1000 / total;     /* tenths of a percent free */
    uint64_t crit_in = c->crit_enter_pct * 10ull, crit_out = c->crit_exit_pct * 10ull;
    uint64_t low_in = c->low_enter_pct * 10ull, low_out = c->low_exit_pct * 10ull;
    if (pct1000 < crit_in) return MG_CRIT;
    if (level == MG_CRIT && pct1000 < crit_out) return MG_CRIT;
    if (pct1000 < low_in) return MG_LOW;
    if (level >= MG_LOW && pct1000 < low_out) return MG_LOW;
    return MG_OK;
}

/* ---------- decisions ---------- */

static inline mg_action *mg_push(mg_action *out, int max, int *n, int kind, int pid, uint64_t old_v, uint64_t new_v) {
    if (*n >= max) return NULL;
    mg_action *a = &out[(*n)++];
    memset(a, 0, sizeof *a);
    a->kind = kind;
    a->pid = pid;
    a->old_value = old_v;
    a->new_value = new_v;
    return a;
}

static inline uint64_t mg_freeze_value(const mg_config *c, const mg_proc *p) {
    uint64_t v = p->priv + c->cap_headroom;
    return v < c->cap_min ? c->cap_min : v;
}

/* Runs the rules over every process. Updates engine state as if every action were applied.
 * Returns the number of actions written to out. */
static inline int mg_decide(const mg_config *c, mg_state *st, mg_proc *procs, int nprocs, uint64_t now, mg_action *out, int max) {
    int n = 0;
    int level = mg_level_next(c, st->level, st->free, st->total);
    if (level != st->level) {
        mg_action *a = mg_push(out, max, &n, MG_ACT_LEVEL, 0, (uint64_t)st->level, (uint64_t)level);
        if (a) {
            a->level = level;
            snprintf(a->reason, MG_REASON, "free %llu of %llu bytes (%llu.%llu%%)",
                     (unsigned long long)st->free, (unsigned long long)st->total,
                     (unsigned long long)(st->free * 1000 / st->total / 10), (unsigned long long)(st->free * 1000 / st->total % 10));
        }
        st->level = level;
        st->level_ns = now;
    }
    for (int i = 0; i < nprocs; ++i) {
        mg_proc *p = &procs[i];
        if (p->protected_ || p->cls == MG_UNMANAGED || p->terminated) continue;
        uint32_t want = mg_effective_tier(c, p);
        if (!p->tier_set || p->tier_applied != want) {
            mg_action *a = mg_push(out, max, &n, MG_ACT_TIER, p->pid, p->tier_set ? p->tier_applied : 0, want);
            if (a) {
                if (want) snprintf(a->reason, MG_REASON, "class %s: allocations fail above %u.%u%% system use", mg_class_names[p->cls], want / 10, want % 10);
                else snprintf(a->reason, MG_REASON, "class %s: no system-use tier", mg_class_names[p->cls]);
                p->tier_set = 1;
                p->tier_applied = want;
            }
        }
        if (p->cls == MG_CRITICAL) continue;
        /* A budget from the configuration is a ceiling the process lives under from the start; a
         * grant raises it for a while, and when the grant ends the ceiling comes back down. */
        uint64_t budget = mg_budget(p);
        if (budget && (!p->cap || (p->cap_reason == MG_CAP_BUDGET && p->cap != budget))) {
            mg_action *a = mg_push(out, max, &n, MG_ACT_CAP, p->pid, p->cap, budget);
            if (a) {
                if (p->grant) snprintf(a->reason, MG_REASON, "budget %llu MiB + grant %llu KiB for %s", (unsigned long long)(p->budget / MG_MIB),
                                       (unsigned long long)(p->grant / 1024), p->name);
                else if (p->cap) snprintf(a->reason, MG_REASON, "grant ended: back to the %llu MiB budget of %s", (unsigned long long)(p->budget / MG_MIB), p->name);
                else snprintf(a->reason, MG_REASON, "budget: the rule for %s gives it %llu MiB", p->name, (unsigned long long)(p->budget / MG_MIB));
                p->cap = budget; p->cap_reason = MG_CAP_BUDGET; p->cap_ns = now;
            }
        }
        uint64_t span = 0, growth = mg_leak_growth(c, p, now, &span);
        if (growth && !p->leak) {
            p->leak = 1;
            uint64_t v = mg_freeze_value(c, p);
            if (!p->cap || p->cap > v) {
                mg_action *a = mg_push(out, max, &n, MG_ACT_CAP, p->pid, p->cap, v);
                if (a) {
                    snprintf(a->reason, MG_REASON, "leak: +%llu bytes in %llu ms and still growing; frozen at current usage",
                             (unsigned long long)growth, (unsigned long long)(span / MG_MS));
                    p->cap = v; p->cap_reason = MG_CAP_LEAK; p->cap_ns = now;
                }
            }
        }
        int pressure = (st->level >= MG_LOW && p->cls == MG_BACKGROUND) || (st->level == MG_CRIT && p->cls == MG_NORMAL);
        uint64_t frz = mg_freeze_value(c, p);
        if (pressure && (!p->cap || (p->cap_reason == MG_CAP_BUDGET && frz < p->cap))) {
            uint64_t v = frz;
            mg_action *a = mg_push(out, max, &n, MG_ACT_CAP, p->pid, p->cap, v);
            if (a) {
                snprintf(a->reason, MG_REASON, "pressure %s: %s processes frozen at current usage", mg_level_names[st->level], mg_class_names[p->cls]);
                p->cap = v; p->cap_reason = MG_CAP_PRESSURE; p->cap_ns = now;
                if (p->freezes < 30) p->freezes++;
            }
        }
        /* A process frozen again and again waits longer each time: 1x, 2x, 4x ... 16x the cooldown. */
        uint64_t wait = c->unfreeze_cooldown_ns << (p->freezes > 1 ? (p->freezes - 1 < 4 ? p->freezes - 1 : 4) : 0);
        if (!pressure && p->cap && p->cap_reason == MG_CAP_PRESSURE && st->level == MG_OK && now - p->cap_ns >= wait) {
            /* released back to its budget, if the rule gives one */
            mg_action *a = mg_push(out, max, &n, budget ? MG_ACT_CAP : MG_ACT_UNCAP, p->pid, p->cap, budget);
            if (a) {
                snprintf(a->reason, MG_REASON, "pressure cleared; released after %llu ms frozen (freeze #%d)%s",
                         (unsigned long long)((now - p->cap_ns) / MG_MS), p->freezes, budget ? ", back to its budget" : "");
                p->cap = budget; p->cap_reason = budget ? MG_CAP_BUDGET : MG_CAP_NONE; p->cap_ns = now;
            }
        }
    }
    if (st->level == MG_CRIT && now - st->level_ns >= c->kill_after_ns) {
        mg_proc *victim = NULL;
        for (int i = 0; i < nprocs; ++i) {
            mg_proc *p = &procs[i];
            if (p->cls == MG_BACKGROUND && p->killable && !p->protected_ && !p->terminated && (!victim || p->priv > victim->priv)) victim = p;
        }
        if (victim) {
            mg_action *a = mg_push(out, max, &n, MG_ACT_TERM, victim->pid, victim->priv, 0);
            if (a) {
                snprintf(a->reason, MG_REASON, "critical for %llu ms after freezing; largest killable background process",
                         (unsigned long long)((now - st->level_ns) / MG_MS));
                victim->terminated = 1;
                st->level_ns = now;          /* give the system time to recover before the next one */
            }
        }
    }
    return n;
}

/* ---------- guarded remote requests (optimizer, operator) ---------- */

/* Shared rate limit for remote changes. Returns 1 if one more change fits in the current second. */
static inline int mg_rate_take(const mg_config *c, mg_state *st, uint64_t now, int dry_run) {
    if (now - st->rate_window_ns >= 1000 * MG_MS) { st->rate_window_ns = now; st->rate_count = 0; }
    if (st->rate_count >= c->remote_rate_per_s) return 0;
    if (!dry_run) st->rate_count++;
    return 1;
}

/* Changes a process's class and/or cap. cls or cap may be -1 (unchanged); cap 0 removes it.
 * Returns 0 if accepted (msg says what will happen), or an errno-style code with msg. Accepted
 * changes are applied to *p (unless dry_run) and the cap action, if any, is written to *cap_action.
 * A class change takes effect through the next mg_decide() (tier action). */
static inline int mg_remote_set_proc(const mg_config *c, mg_state *st, mg_proc *p, int cls, int64_t cap, int dry_run,
                              uint64_t now, mg_action *cap_action, int *has_cap_action, char *msg, size_t msgn) {
    *has_cap_action = 0;
    if (p->protected_) { snprintf(msg, msgn, "%s (%d) is protected", p->name, p->pid); return 1; /* EPERM */ }
    if (cls != -1 && (cls < 0 || cls >= MG_NCLASS)) { snprintf(msg, msgn, "unknown class %d", cls); return 22; /* EINVAL */ }
    if (cls == MG_CRITICAL && p->cls != MG_CRITICAL) { snprintf(msg, msgn, "the critical class is assigned by configuration only"); return 1; }
    if (p->cls == MG_CRITICAL && cls != -1 && cls != MG_CRITICAL) { snprintf(msg, msgn, "%s is critical and cannot be demoted remotely", p->name); return 1; }
    if (p->cls == MG_CRITICAL && cap > 0) { snprintf(msg, msgn, "critical processes are never capped"); return 1; }
    if (cap < -1) { snprintf(msg, msgn, "invalid cap"); return 22; }
    if (p->remote_ns && now - p->remote_ns < c->remote_cooldown_ns) {
        snprintf(msg, msgn, "cooldown: last change %llu ms ago (minimum %llu ms)",
                 (unsigned long long)((now - p->remote_ns) / MG_MS), (unsigned long long)(c->remote_cooldown_ns / MG_MS));
        return 16; /* EBUSY */
    }
    if (!mg_rate_take(c, st, now, dry_run)) { snprintf(msg, msgn, "rate limit: at most %u remote changes per second", c->remote_rate_per_s); return 11; /* EAGAIN */ }
    uint64_t new_cap = cap < 0 ? p->cap : (uint64_t)cap;
    int clamped = 0;
    if (cap > 0 && new_cap < c->cap_min) { new_cap = c->cap_min; clamped = 1; }
    /* The rule's budget (plus any grant) is a ceiling: a remote cap can only be tighter, and removing it
     * restores it. */
    uint64_t budget = mg_budget(p);
    if (cap >= 0 && budget && (new_cap == 0 || new_cap > budget)) { new_cap = budget; clamped = 2; }
    int new_cls = cls < 0 ? p->cls : cls;
    snprintf(msg, msgn, "%s%s (%d): class %s -> %s, cap %llu -> %llu%s", dry_run ? "dry-run, would set " : "", p->name, p->pid,
             mg_class_names[p->cls], mg_class_names[new_cls], (unsigned long long)p->cap, (unsigned long long)new_cap,
             clamped == 1 ? " (raised to cap.min)" : clamped == 2 ? " (kept within its budget)" : "");
    if (dry_run) return 0;
    p->remote_ns = now;
    if (new_cls != p->cls) { p->cls = new_cls; p->src = MG_SRC_REMOTE; }
    if (cap >= 0 && new_cap != p->cap) {
        memset(cap_action, 0, sizeof *cap_action);
        cap_action->kind = new_cap ? MG_ACT_CAP : MG_ACT_UNCAP;
        cap_action->pid = p->pid;
        cap_action->old_value = p->cap;
        cap_action->new_value = new_cap;
        *has_cap_action = 1;
        p->cap = new_cap;
        p->cap_reason = !new_cap ? MG_CAP_NONE : (budget && new_cap == budget) ? MG_CAP_BUDGET : MG_CAP_REMOTE;
        p->cap_ns = now;
    }
    return 0;
}

/* Changes a class's tier, clamped to its bounds. Same return convention. */
static inline int mg_remote_set_tier(mg_config *c, mg_state *st, int cls, uint32_t tier, int dry_run, uint64_t now, char *msg, size_t msgn) {
    if (cls != MG_NORMAL && cls != MG_BACKGROUND) { snprintf(msg, msgn, "only normal and background tiers can change"); return 1; }
    uint32_t v = tier < c->tier_min[cls] ? c->tier_min[cls] : tier > c->tier_max[cls] ? c->tier_max[cls] : tier;
    if (v == c->tier[cls]) { snprintf(msg, msgn, "%s tier already %u", mg_class_names[cls], v); return 0; }
    if (!mg_rate_take(c, st, now, dry_run)) { snprintf(msg, msgn, "rate limit: at most %u remote changes per second", c->remote_rate_per_s); return 11; }
    snprintf(msg, msgn, "%s%s tier %u -> %u%s", dry_run ? "dry-run, would set " : "", mg_class_names[cls], c->tier[cls], v,
             v != tier ? " (clamped to class bounds)" : "");
    if (!dry_run) c->tier[cls] = v;
    return 0;
}

/* ---------- controller lease (fallback when the host controller stops) ----------
 *
 * A host controller (memgov-studio's advisor or solver) holds a lease that it renews about once a
 * second. Its tier and cap changes only make sense while it is alive: if it hangs, crashes or loses
 * the link, the lease expires and memgov falls back to its own rules. The fallback puts every
 * class tier back to its configured value and removes every cap set remotely; caps memgov set
 * itself (leak, pressure) stay. */

#define MG_HOLDER 16

typedef struct {
    int active;
    char holder[MG_HOLDER], mode[MG_HOLDER];
    uint64_t granted_ns, renewed_ns, expires_ns;
    uint32_t ms;
    uint64_t renewals;
    /* Fenced (v2) leases: the holder gets a token (epoch, nonce) and every control request must carry
     * it. The epoch grows on every grant, so a controller that lost the lease (expired, preempted)
     * can never have a request accepted again with its old token. */
    int fenced;
    uint32_t priority;              /* a higher priority may preempt a lower one (standby < primary) */
    uint64_t epoch, nonce;
} mg_lease;

enum { MG_LEASE_RENEWED = 0, MG_LEASE_GRANTED = 1, MG_LEASE_RELEASED = 2, MG_LEASE_NONE = 3 };

/* Records a configuration's tiers as the ones a fallback returns to. Call after loading it. */
static inline void mg_config_commit(mg_config *c, uint32_t base[MG_NCLASS]) {
    for (int k = 0; k < MG_NCLASS; ++k) base[k] = c->tier[k];
}

/* Grants, renews (same holder and mode) or releases (ms = 0) the lease.
 * Returns MG_LEASE_GRANTED for a new holder or mode (worth an event), MG_LEASE_RENEWED for a plain
 * renewal, MG_LEASE_RELEASED when an active lease is given up, MG_LEASE_NONE for a release without one. */
static inline int mg_lease_update(mg_lease *l, const char *holder, const char *mode, uint32_t ms, uint64_t now) {
    if (l->active && l->fenced) return MG_LEASE_NONE;   /* legacy requests never touch a fenced lease */
    if (!ms) {
        if (!l->active) return MG_LEASE_NONE;
        l->active = 0;
        return MG_LEASE_RELEASED;
    }
    int same = l->active && strncmp(l->holder, holder, MG_HOLDER) == 0 && strncmp(l->mode, mode, MG_HOLDER) == 0;
    if (!same) {
        snprintf(l->holder, MG_HOLDER, "%s", holder);
        snprintf(l->mode, MG_HOLDER, "%s", mode);
        l->granted_ns = now;
        l->renewals = 0;
    } else {
        l->renewals++;
    }
    l->active = 1;
    l->fenced = 0;
    l->priority = 0;
    l->ms = ms;
    l->renewed_ns = now;
    l->expires_ns = now + (uint64_t)ms * MG_MS;
    if (!same) l->epoch++;          /* a legacy grant also ends every older fenced token */
    return same ? MG_LEASE_RENEWED : MG_LEASE_GRANTED;
}

/* Fenced lease (DCMD_MEMGOV_LEASE2). token (epoch, nonce) = 0 asks for the lease; the current token
 * renews it (ms > 0) or releases it (ms = 0). Arbitration happens here, in the target, so two
 * controllers can never both hold accepted control:
 *   - free lease (none, expired, or legacy-held by nobody) -> GRANTED with a new epoch;
 *   - held by another controller: PREEMPT if priority is strictly higher (the caller must undo the
 *     old holder's changes first, as for a fallback), else BUSY;
 *   - renew/release with a token that is not the current one -> STALE (re-acquire from scratch).
 * new_nonce must be unpredictable to other clients (memgov draws it from the kernel's random source). */
enum { MG_L2_GRANTED = 0, MG_L2_RENEWED, MG_L2_RELEASED, MG_L2_PREEMPTED, MG_L2_BUSY, MG_L2_STALE };
static const char *const mg_l2_names[6] __attribute__((unused)) = { "granted", "renewed", "released", "preempted", "busy", "stale" };

static inline int mg_lease_token_ok(const mg_lease *l, uint64_t epoch, uint64_t nonce, uint64_t now) {
    return l->active && l->fenced && now <= l->expires_ns && epoch == l->epoch && nonce == l->nonce;
}

static inline int mg_lease2_update(mg_lease *l, const char *holder, const char *mode, uint32_t priority, uint32_t ms,
                                   uint64_t epoch, uint64_t nonce, uint64_t new_nonce, uint64_t now) {
    int live = l->active && now <= l->expires_ns;
    if (epoch || nonce) {
        if (!live || !l->fenced || epoch != l->epoch || nonce != l->nonce) return MG_L2_STALE;
        if (!ms) { l->active = 0; return MG_L2_RELEASED; }
        l->renewals++;
        l->ms = ms;
        l->renewed_ns = now;
        l->expires_ns = now + (uint64_t)ms * MG_MS;
        return MG_L2_RENEWED;
    }
    if (!ms) return MG_L2_STALE;                        /* nothing to release without a token */
    int result = MG_L2_GRANTED;
    if (live) {
        uint32_t held = l->fenced ? l->priority : 0;   /* a legacy holder has the lowest priority */
        if (priority <= held) return MG_L2_BUSY;
        result = MG_L2_PREEMPTED;
    }
    snprintf(l->holder, MG_HOLDER, "%s", holder);
    snprintf(l->mode, MG_HOLDER, "%s", mode);
    l->active = 1;
    l->fenced = 1;
    l->priority = priority;
    l->epoch++;
    l->nonce = new_nonce ? new_nonce : 1;
    l->granted_ns = l->renewed_ns = now;
    l->renewals = 0;
    l->ms = ms;
    l->expires_ns = now + (uint64_t)ms * MG_MS;
    return result;
}

static inline int mg_lease_expired(const mg_lease *l, uint64_t now) {
    return l->active && now > l->expires_ns;
}

/* Undoes what remote controllers changed: tiers back to base, remote caps removed. Writes the
 * UNCAP actions (tier changes follow from the next mg_decide()). Returns the number of actions;
 * *tiers_reverted gets how many class tiers changed. */
static inline int mg_fallback(mg_config *c, const uint32_t base[MG_NCLASS], mg_proc *procs, int nprocs, uint64_t now,
                              mg_action *out, int max, int *tiers_reverted) {
    int n = 0, t = 0;
    for (int k = MG_NORMAL; k <= MG_BACKGROUND; ++k)
        if (c->tier[k] != base[k]) { c->tier[k] = base[k]; t++; }
    for (int i = 0; i < nprocs; ++i) {
        mg_proc *p = &procs[i];
        if (!p->cap || p->cap_reason != MG_CAP_REMOTE) continue;
        uint64_t budget = mg_budget(p);
        mg_action *a = mg_push(out, max, &n, budget ? MG_ACT_CAP : MG_ACT_UNCAP, p->pid, p->cap, budget);
        if (!a) break;
        snprintf(a->reason, MG_REASON, "controller gone: remote cap removed%s, memgov rules decide again", budget ? " (back to its budget)" : "");
        p->cap = budget; p->cap_reason = budget ? MG_CAP_BUDGET : MG_CAP_NONE; p->cap_ns = now;
        p->remote_ns = 0;               /* the next controller is not held back by the old cooldown */
    }
    if (tiers_reverted) *tiers_reverted = t;
    return n;
}

#endif
