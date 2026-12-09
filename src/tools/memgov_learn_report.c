/*
 * memgov-learn-report - exact per-iteration metrics of a learned-rules experiment run
 * (scripts\run-learning.ps1). Portable C11; reads only what the run recorded, invents nothing.
 *
 * Usage: memgov-learn-report <run_dir>
 *   <run_dir>/stream.ndjson    memgov's telemetry stream for the whole run (memgovctl stream 0)
 *   <run_dir>/scenario.log     the scenario's output (@@E iteration markers, @@R map-updater counters)
 *   <run_dir>/signals.ndjson   optional: link kill/stall signals with their target-clock times
 * Prints a JSON report (one object) on stdout and writes <run_dir>/report.json and report.md.
 *
 * An iteration starts when memgov sees map-updater appear (process_create or process_exec) and its
 * window is the next 30 s (the burst starts 2 s after the program, holds 12 s, the program exits at
 * 18 s). Per window: lowest free RAM, time spent at LOW and CRITICAL (sum of sample intervals at that
 * level), whether memgov entered LOW, learned-rule firings, memory credited by proactive reclaims and
 * by all reclaim acknowledgements, fallbacks, and map-updater's failed allocations.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../common/mg_json.h"
#include "../common/mg_util.h"

#define MAX_IT 256
#define WINDOW_NS 30000000000ull

typedef struct {
    uint64_t t0;
    uint64_t min_free, total, low_ns, crit_ns;
    int entered_low, entered_crit;
    int fired, would_fire;
    uint64_t proactive_credited, proactive_want, reclaim_credited, rule_credited, planner_credited;
    int proactive_n, fallbacks, levels_low;
    long long fails;
    int have_fails;
} it_t;

static it_t it[MAX_IT];
static int nit;

typedef struct { uint64_t t; char reason[96]; } fb_t;
static fb_t fbs[256];
static int nfb;
static uint64_t sig_t[64];
static int nsig;
static char sig_kind[64][8];

static it_t *window_of(uint64_t t) {
    for (int i = nit - 1; i >= 0; --i) if (t >= it[i].t0 && t < it[i].t0 + WINDOW_NS) return &it[i];
    return NULL;
}

static char *slurp(const char *path, long *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *b = malloc((size_t)n + 1);
    if (!b) { fclose(f); return NULL; }
    long got = (long)fread(b, 1, (size_t)n, f);
    fclose(f);
    b[got] = 0;
    *len = got;
    return b;
}

static mj_tok toks[16384];

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: memgov-learn-report <run_dir>\n"); return 2; }
    char path[600];
    long len;
    snprintf(path, sizeof path, "%s/stream.ndjson", argv[1]);
    char *s = slurp(path, &len);
    if (!s) { fprintf(stderr, "memgov-learn-report: cannot read %s\n", path); return 1; }
    uint64_t prev_t = 0, first_t = 0, last_t = 0;
    int prev_level = 0, records = 0, bad = 0;
    uint64_t run_low_ns = 0, run_crit_ns = 0, run_min_free = UINT64_MAX, total = 0;
    int run_rule_loaded = 0;
    for (char *line = s, *nl; line && *line; line = nl ? nl + 1 : NULL) {
        nl = strchr(line, '\n');
        size_t n = nl ? (size_t)(nl - line) : strlen(line);
        if (!n) continue;
        mj_doc d;
        if (mj_parse(&d, line, n, toks, 16384) < 0) { bad++; continue; }
        records++;
        char type[16];
        mj_str(&d, mj_get(&d, 0, "type"), type, sizeof type);
        uint64_t t = (uint64_t)mj_u64(&d, mj_get(&d, 0, "t_ns"), 0);
        if (!strcmp(type, "sample")) {
            uint64_t fr = (uint64_t)mj_u64(&d, mj_get(&d, 0, "free"), 0);
            total = (uint64_t)mj_u64(&d, mj_get(&d, 0, "total"), total);
            char lv[16];
            mj_str(&d, mj_get(&d, 0, "level"), lv, sizeof lv);
            int level = !strcmp(lv, "critical") ? 2 : !strcmp(lv, "low") ? 1 : 0;
            if (!first_t) first_t = t;
            last_t = t;
            uint64_t dt = prev_t && t > prev_t && t - prev_t < 5000000000ull ? t - prev_t : 0;
            if (prev_level == 1) run_low_ns += dt;
            if (prev_level == 2) run_crit_ns += dt;
            if (fr < run_min_free) run_min_free = fr;
            it_t *w = window_of(t);
            if (w) {
                if (prev_level == 1) w->low_ns += dt;
                if (prev_level == 2) w->crit_ns += dt;
                if (fr < w->min_free) w->min_free = fr;
                w->total = total;
                if (level >= 1) w->entered_low = 1;
                if (level >= 2) w->entered_crit = 1;
            }
            prev_t = t;
            prev_level = level;
            continue;
        }
        if (!strcmp(type, "decision")) {
            char action[16], nw[16];
            mj_str(&d, mj_get(&d, 0, "action"), action, sizeof action);
            mj_str(&d, mj_get(&d, 0, "new"), nw, sizeof nw);
            if (!strcmp(action, "level") && (!strcmp(nw, "low") || !strcmp(nw, "critical"))) {
                it_t *w = window_of(t);
                if (w) { w->levels_low++; w->entered_low = 1; if (!strcmp(nw, "critical")) w->entered_crit = 1; }
            }
            continue;
        }
        if (strcmp(type, "event")) continue;
        char kind[32], name[48];
        mj_str(&d, mj_get(&d, 0, "kind"), kind, sizeof kind);
        mj_str(&d, mj_get(&d, 0, "name"), name, sizeof name);
        if ((!strcmp(kind, "process_create") || !strcmp(kind, "process_exec")) && !strcmp(name, "map-updater")) {
            if (nit && t - it[nit - 1].t0 < 20000000000ull) continue;
            if (nit >= MAX_IT) continue;
            memset(&it[nit], 0, sizeof it[nit]);
            it[nit].t0 = t;
            it[nit].min_free = UINT64_MAX;
            it[nit].fails = -1;
            nit++;
            continue;
        }
        it_t *w = window_of(t);
        if (!strcmp(kind, "rule_fired")) { if (w) w->fired++; }
        else if (!strcmp(kind, "rule_would_fire")) { if (w) w->would_fire++; }
        else if (!strcmp(kind, "proactive_reclaim")) {
            if (w) {
                char src[40];
                uint64_t cr = (uint64_t)mj_u64(&d, mj_get(&d, 0, "credited"), 0);
                mj_str(&d, mj_get(&d, 0, "source"), src, sizeof src);
                w->proactive_n++;
                w->proactive_credited += cr;
                if (!strncmp(src, "rule:", 5)) w->rule_credited += cr; else w->planner_credited += cr;
                w->proactive_want += (uint64_t)mj_u64(&d, mj_get(&d, 0, "want"), 0);
            }
        } else if (!strcmp(kind, "reclaim_ack")) {
            if (w) w->reclaim_credited += (uint64_t)mj_u64(&d, mj_get(&d, 0, "credited"), 0);
        } else if (!strcmp(kind, "fallback")) {
            if (w) w->fallbacks++;
            if (nfb < 256) { fbs[nfb].t = t; mj_str(&d, mj_get(&d, 0, "reason"), fbs[nfb].reason, sizeof fbs[nfb].reason); nfb++; }
        } else if (!strcmp(kind, "ruleset_loaded")) run_rule_loaded++;
    }
    free(s);
    /* map-updater's failed allocations, from the scenario log (@@R iteration=N @@M ... fails=K) */
    snprintf(path, sizeof path, "%s/scenario.log", argv[1]);
    s = slurp(path, &len);
    if (s) {
        for (char *p = strstr(s, "@@R iteration="); p; p = strstr(p + 1, "@@R iteration=")) {
            int k = 0;
            for (char *q = s; q < p; ) { char *r = strstr(q, "@@R iteration="); if (!r || r >= p) break; k++; q = r + 1; }
            char *f = strstr(p, "fails=");
            char *eol = strchr(p, '\n');
            if (k < nit && f && (!eol || f < eol)) { it[k].fails = atoll(f + 6); it[k].have_fails = 1; }
        }
        free(s);
    }
    /* link kill/stall signals and the fallback that followed each */
    snprintf(path, sizeof path, "%s/signals.ndjson", argv[1]);
    s = slurp(path, &len);
    if (s) {
        for (char *line = strtok(s, "\n"); line && nsig < 64; line = strtok(NULL, "\n")) {
            mj_doc d;
            if (mj_parse(&d, line, strlen(line), toks, 16384) < 0) continue;
            sig_t[nsig] = (uint64_t)mj_u64(&d, mj_get(&d, 0, "t_ns"), 0);
            mj_str(&d, mj_get(&d, 0, "kind"), sig_kind[nsig], sizeof sig_kind[nsig]);
            nsig++;
        }
        free(s);
    }
    static char out[256 * 1024], md[64 * 1024];
    mw_buf w, m;
    mw_init(&w, out, sizeof out);
    mw_init(&m, md, sizeof md);
    double mib = 1024.0 * 1024.0;
    int low_its = 0, crit_its = 0, fired_its = 0;
    uint64_t low_ms_sum = 0;
    mw(&w, "{\"rulesets_loaded\":%d,\"records\":%d,\"unparsed\":%d,\"duration_s\":%.1f,\"total\":%llu,\"run_low_ms\":%llu,\"run_critical_ms\":%llu,\"run_min_free\":%llu,\"iterations\":[",
       run_rule_loaded, records, bad, last_t > first_t ? (double)(last_t - first_t) / 1e9 : 0, (unsigned long long)total, (unsigned long long)(run_low_ns / 1000000ull),
       (unsigned long long)(run_crit_ns / 1000000ull), (unsigned long long)(run_min_free == UINT64_MAX ? 0 : run_min_free));
    mw(&m, "| it | min free MiB (%%) | LOW ms | CRIT ms | entered LOW | rule fired / would | by rule MiB | by planner MiB | all reclaim acks MiB | fallbacks | map-updater fails |\n");
    mw(&m, "|---:|---:|---:|---:|:---:|:---:|---:|---:|---:|---:|---:|\n");
    for (int i = 0; i < nit; ++i) {
        it_t *x = &it[i];
        if (x->min_free == UINT64_MAX) x->min_free = 0;
        double pct = x->total ? 100.0 * (double)x->min_free / (double)x->total : 0;
        low_its += x->entered_low;
        crit_its += x->entered_crit;
        fired_its += x->fired > 0;
        low_ms_sum += x->low_ns / 1000000ull;
        mw(&w, "%s{\"n\":%d,\"t0_ns\":%llu,\"min_free\":%llu,\"min_free_pct\":%.2f,\"low_ms\":%llu,\"critical_ms\":%llu,\"entered_low\":%s,\"entered_critical\":%s,"
               "\"rule_fired\":%d,\"rule_would_fire\":%d,\"proactive\":%d,\"proactive_want\":%llu,\"proactive_credited\":%llu,\"rule_credited\":%llu,\"planner_credited\":%llu,\"reclaim_credited\":%llu,"
               "\"fallbacks\":%d,\"fails\":%lld}",
           i ? "," : "", i + 1, (unsigned long long)x->t0, (unsigned long long)x->min_free, pct, (unsigned long long)(x->low_ns / 1000000ull),
           (unsigned long long)(x->crit_ns / 1000000ull), x->entered_low ? "true" : "false", x->entered_crit ? "true" : "false", x->fired, x->would_fire,
           x->proactive_n, (unsigned long long)x->proactive_want, (unsigned long long)x->proactive_credited, (unsigned long long)x->rule_credited,
           (unsigned long long)x->planner_credited, (unsigned long long)x->reclaim_credited,
           x->fallbacks, x->have_fails ? x->fails : -1ll);
        mw(&m, "| %d | %.0f (%.1f%%) | %llu | %llu | %s | %d / %d | %.0f | %.0f | %.0f | %d | %s%lld |\n", i + 1, (double)x->min_free / mib, pct,
           (unsigned long long)(x->low_ns / 1000000ull), (unsigned long long)(x->crit_ns / 1000000ull), x->entered_low ? "yes" : "no", x->fired, x->would_fire,
           (double)x->rule_credited / mib, (double)x->planner_credited / mib, (double)x->reclaim_credited / mib, x->fallbacks, x->have_fails ? "" : "n/a ",
           x->have_fails ? x->fails : 0ll);
    }
    mw(&w, "],\"summary\":{\"iterations\":%d,\"entered_low\":%d,\"entered_critical\":%d,\"rule_fired\":%d,\"low_ms_total\":%llu},\"fallbacks\":[", nit, low_its,
       crit_its, fired_its, (unsigned long long)low_ms_sum);
    for (int i = 0; i < nfb; ++i) { mw(&w, "%s{\"t_ns\":%llu,\"reason\":", i ? "," : "", (unsigned long long)fbs[i].t); mw_str(&w, fbs[i].reason); mw(&w, "}"); }
    mw(&w, "],\"signals\":[");
    mw(&m, "\n%d iterations, %d entered LOW (%d CRITICAL), learned rule fired in %d, %llu ms at LOW in total.\n", nit, low_its, crit_its, fired_its,
       (unsigned long long)low_ms_sum);
    for (int i = 0; i < nsig; ++i) {
        uint64_t after = 0;
        const char *why = "";
        for (int k = 0; k < nfb; ++k) if (fbs[k].t >= sig_t[i]) { after = fbs[k].t; why = fbs[k].reason; break; }
        mw(&w, "%s{\"kind\":\"%s\",\"t_ns\":%llu,\"fallback_t_ns\":%llu,\"latency_ms\":%.3f,\"reason\":", i ? "," : "", sig_kind[i], (unsigned long long)sig_t[i],
           (unsigned long long)after, after ? (double)(after - sig_t[i]) / 1e6 : -1.0);
        mw_str(&w, why);
        mw(&w, "}");
        if (i == 0) mw(&m, "\n| signal | fallback after (ms) | memgov's reason |\n|---|---:|---|\n");
        mw(&m, "| %s | %.3f | %s |\n", sig_kind[i], after ? (double)(after - sig_t[i]) / 1e6 : -1.0, why);
    }
    mw(&w, "]}\n");
    if (w.overflow || m.overflow) { fprintf(stderr, "memgov-learn-report: report too large\n"); return 1; }
    fputs(out, stdout);
    snprintf(path, sizeof path, "%s/report.json", argv[1]);
    FILE *f = fopen(path, "wb");
    if (f) { fputs(out, f); fclose(f); }
    snprintf(path, sizeof path, "%s/report.md", argv[1]);
    f = fopen(path, "wb");
    if (f) { fputs(md, f); fclose(f); }
    return 0;
}
