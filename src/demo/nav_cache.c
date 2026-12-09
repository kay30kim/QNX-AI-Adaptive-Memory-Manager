/*
 * nav-cache - demo "navigation" process, normal class, cooperative.
 *
 * Every --period-s seconds a route recalculation fills a tile cache of --spike-mib MiB over about
 * one second, keeps it --hold-s seconds and drops it. When memgov warns (LOW or CRITICAL) it drops
 * the cache at once, reports how much it released, and uses a small cache (--degraded-mib) until
 * the level is OK again. With --cooperative 0 it ignores warnings.
 *
 * Usage: nav-cache [--period-s N] [--spike-mib N] [--hold-s N] [--degraded-mib N] [--cooperative 0|1] [--seconds N]
 * Prints "@@N key=value ..." once per second and reports the same counters to memgov.
 */
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../libmemgov/libmemgov.h"

#define CHUNK (8u * 1024u * 1024u)
#define MIN_CHUNKS 256   /* 2 GiB; more when --spike-mib needs it (sizes scale with the target's RAM) */

static volatile sig_atomic_t running = 1;
static void on_stop(int sig) { (void)sig; running = 0; }

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void **cache;
static int cache_slots;
static int held;

static uint64_t drop_cache(void) {
    uint64_t released = (uint64_t)held * CHUNK;
    for (int i = 0; i < held; ++i) free(cache[i]);
    held = 0;
    return released;
}

int main(int argc, char **argv) {
    unsigned period_s = 8, spike_mib = 160, hold_s = 4, degraded_mib = 16, seconds = 0;
    int cooperative = 1;
    for (int i = 1; i + 1 < argc; i += 2) {
        const char *k = argv[i], *v = argv[i + 1];
        if (strcmp(k, "--period-s") == 0) period_s = (unsigned)atoi(v);
        else if (strcmp(k, "--spike-mib") == 0) spike_mib = (unsigned)atoi(v);
        else if (strcmp(k, "--hold-s") == 0) hold_s = (unsigned)atoi(v);
        else if (strcmp(k, "--degraded-mib") == 0) degraded_mib = (unsigned)atoi(v);
        else if (strcmp(k, "--cooperative") == 0) cooperative = atoi(v);
        else if (strcmp(k, "--seconds") == 0) seconds = (unsigned)atoi(v);
        else { fprintf(stderr, "usage: nav-cache [--period-s N] [--spike-mib N] [--hold-s N] [--degraded-mib N] [--cooperative 0|1] [--seconds N]\n"); return 2; }
    }
    if (!period_s || hold_s + 1 >= period_s || spike_mib / 8 > (1u << 20) || degraded_mib / 8 > (1u << 20)) { fprintf(stderr, "nav-cache: invalid timing or size\n"); return 2; }
    unsigned slots = (spike_mib > degraded_mib ? spike_mib : degraded_mib) / 8 + 1;
    cache_slots = slots > MIN_CHUNKS ? (int)slots : MIN_CHUNKS;
    cache = calloc((size_t)cache_slots, sizeof *cache);
    if (!cache) { fprintf(stderr, "nav-cache: no memory for the chunk table\n"); return 1; }
    signal(SIGTERM, on_stop);
    signal(SIGINT, on_stop);
    memgov_client_t mg;
    int connected = memgov_connect(&mg, "nav-cache") == 0;
    printf("nav-cache: spikes of %u MiB every %u s, cooperative %d, memgov %s\n", spike_mib, period_s, cooperative,
           connected ? "connected" : "not running");
    fflush(stdout);

    uint64_t start = now_ns(), report_at = start + 1000000000ull;
    uint64_t fails = 0, released_total = 0, released_pending = 0, drops = 0, spikes = 0;
    int level = connected ? mg.level : 0;
    uint64_t cycle_start = start;
    while (running && (!seconds || now_ns() - start < (uint64_t)seconds * 1000000000ull)) {
        uint64_t now = now_ns();
        uint64_t t = now - cycle_start;
        if (t >= (uint64_t)period_s * 1000000000ull) { cycle_start = now; t = 0; spikes++; }
        int degraded = cooperative && level >= MEMGOV_LEVEL_LOW;
        int target = (int)((degraded ? degraded_mib : spike_mib) / 8);
        if (target > cache_slots) target = cache_slots;
        if (t < 1000000000ull) {
            /* filling: spread the chunks over the first second */
            int want = (int)((uint64_t)target * (t / 1000000ull + 100) / 1000);
            if (want > target) want = target;
            while (held < want) {
                void *p = malloc(CHUNK);
                if (!p) { fails++; break; }
                memset(p, 0x3c, CHUNK);
                cache[held++] = p;
            }
        } else if (t >= (uint64_t)(1 + hold_s) * 1000000000ull && held) {
            drop_cache();
        }
        while (held > target) free(cache[--held]);
        if (now >= report_at) {
            printf("@@N t_ns=%llu cache_bytes=%llu level=%d degraded=%d fails=%llu drops=%llu released_bytes=%llu spikes=%llu\n",
                   (unsigned long long)now, (unsigned long long)((uint64_t)held * CHUNK), level, degraded, (unsigned long long)fails,
                   (unsigned long long)drops, (unsigned long long)released_total, (unsigned long long)spikes);
            fflush(stdout);
            if (connected) {
                const char *keys[] = { "cache_bytes", "level", "degraded", "fails", "drops" };
                int64_t vals[] = { (int64_t)((uint64_t)held * CHUNK), level, degraded, (int64_t)fails, (int64_t)drops };
                memgov_report(&mg, released_pending, 5, keys, vals);
                released_pending = 0;
            }
            report_at += 1000000000ull;
        }
        int warned = connected ? memgov_wait(&mg, 50) : (memgov_wait(&mg, 50), -1);
        if (warned >= 0) {
            level = warned;
            if (cooperative && level >= MEMGOV_LEVEL_LOW && held) {
                uint64_t r = drop_cache();
                released_total += r;
                released_pending += r;
                drops++;
                printf("nav-cache: memgov level %d, released %llu bytes\n", level, (unsigned long long)r);
                fflush(stdout);
                if (connected) memgov_report(&mg, r, 0, NULL, NULL);
                released_pending = 0;
            }
        }
    }
    drop_cache();
    printf("nav-cache: done fails=%llu drops=%llu released_bytes=%llu\n", (unsigned long long)fails, (unsigned long long)drops,
           (unsigned long long)released_total);
    memgov_disconnect(&mg);
    return 0;
}
