/*
 * mem-hog - demo background workload. Installed under two names:
 *   media-indexer  (--mode leak)  allocates --rate-mib MiB/s and never frees: a leak.
 *   ota-update     (--mode burst) after --start-s, tries to hold --burst-mib MiB for --hold-s, then
 *                                 releases it: a large legitimate download buffer.
 * The mode defaults from the executable name ("ota" -> burst, otherwise leak).
 * Failed allocations are counted and retried every chunk interval; memory is touched so it is real.
 *
 * Usage: mem-hog [--mode leak|burst] [--rate-mib N] [--chunk-mib N] [--burst-mib N] [--start-s N]
 *                [--hold-s N] [--seconds N]
 * Prints "@@H key=value ..." once per second and reports the same counters to memgov.
 */
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../libmemgov/libmemgov.h"

#define MIN_CHUNKS 4096   /* chunk slots at least (8 GiB of 2 MiB chunks); more when the sizes need them */

static volatile sig_atomic_t running = 1;
static void on_stop(int sig) { (void)sig; running = 0; }

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void sleep_ns(uint64_t ns) {
    struct timespec ts = { (time_t)(ns / 1000000000ull), (long)(ns % 1000000000ull) };
    nanosleep(&ts, NULL);
}

int main(int argc, char **argv) {
    const char *base = strrchr(argv[0], '/');
    base = base ? base + 1 : argv[0];
    int burst = strstr(base, "ota") != NULL;
    unsigned rate_mib = 20, chunk_mib = 2, burst_mib = 450, start_s = 0, hold_s = 30, seconds = 0;
    for (int i = 1; i + 1 < argc; i += 2) {
        const char *k = argv[i], *v = argv[i + 1];
        if (strcmp(k, "--mode") == 0) burst = strcmp(v, "burst") == 0;
        else if (strcmp(k, "--rate-mib") == 0) rate_mib = (unsigned)atoi(v);
        else if (strcmp(k, "--chunk-mib") == 0) chunk_mib = (unsigned)atoi(v);
        else if (strcmp(k, "--burst-mib") == 0) burst_mib = (unsigned)atoi(v);
        else if (strcmp(k, "--start-s") == 0) start_s = (unsigned)atoi(v);
        else if (strcmp(k, "--hold-s") == 0) hold_s = (unsigned)atoi(v);
        else if (strcmp(k, "--seconds") == 0) seconds = (unsigned)atoi(v);
        else { fprintf(stderr, "usage: %s [--mode leak|burst] [--rate-mib N] [--chunk-mib N] [--burst-mib N] [--start-s N] [--hold-s N] [--seconds N]\n", base); return 2; }
    }
    if (!chunk_mib || !rate_mib || chunk_mib > 64) { fprintf(stderr, "%s: invalid sizes\n", base); return 2; }
    signal(SIGTERM, on_stop);
    signal(SIGINT, on_stop);
    memgov_client_t mg;
    int connected = memgov_connect(&mg, base) == 0;
    printf("%s: mode %s, memgov %s\n", base, burst ? "burst" : "leak", connected ? "connected" : "not running");
    fflush(stdout);

    /* Room for the whole burst or the whole leak (sizes scale with the target's RAM). */
    uint64_t most_mib = burst ? burst_mib : (uint64_t)rate_mib * seconds;
    uint64_t slots = most_mib / chunk_mib + 2;
    const int max_chunks = slots > MIN_CHUNKS ? (slots > 1u << 24 ? 1 << 24 : (int)slots) : MIN_CHUNKS;
    void **chunks = calloc((size_t)max_chunks, sizeof *chunks);
    if (!chunks) { fprintf(stderr, "%s: no memory for %d chunk slots\n", base, max_chunks); return 1; }
    int held = 0;
    const size_t chunk = (size_t)chunk_mib * 1024 * 1024;
    /* leak: one chunk every chunk/rate seconds; burst: as fast as possible, retry every 100 ms */
    const uint64_t interval = burst ? 100000000ull : (uint64_t)chunk_mib * 1000000000ull / rate_mib;
    const int burst_chunks = (int)(burst_mib / chunk_mib);
    uint64_t start = now_ns(), report_at = start + 1000000000ull, hold_until = 0;
    uint64_t fails = 0, allocated = 0;
    int phase = 0;   /* burst: 0 waiting, 1 filling, 2 holding, 3 released */
    while (running && (!seconds || now_ns() - start < (uint64_t)seconds * 1000000000ull)) {
        uint64_t now = now_ns();
        int want = 0;
        if (!burst) want = held < max_chunks;
        else if (phase == 0 && now - start >= (uint64_t)start_s * 1000000000ull) { phase = 1; }
        if (burst && phase == 1) want = held < burst_chunks && held < max_chunks;
        if (want) {
            /* A burst asks for everything at once (a step, not a ramp); a leak adds one chunk. */
            int tries = burst ? burst_chunks : 1;
            for (int t = 0; t < tries && held < (burst ? burst_chunks : max_chunks); ++t) {
                void *p = malloc(chunk);
                if (!p) { fails++; break; }
                memset(p, 0x5a, chunk);
                chunks[held++] = p;
                allocated += chunk;
            }
            if (burst && held >= burst_chunks) { phase = 2; hold_until = now_ns() + (uint64_t)hold_s * 1000000000ull; }
        }
        if (burst && phase == 1 && fails && now - start >= (uint64_t)(start_s + 10) * 1000000000ull) {
            phase = 2;   /* could not get everything in 10 s: keep what it has */
            hold_until = now_ns() + (uint64_t)hold_s * 1000000000ull;
        }
        if (burst && phase == 2 && now_ns() >= hold_until) {
            for (int i = 0; i < held; ++i) free(chunks[i]);
            held = 0;
            phase = 3;
        }
        now = now_ns();
        if (now >= report_at) {
            printf("@@H t_ns=%llu mode=%s held_bytes=%llu allocated_bytes=%llu fails=%llu phase=%d\n", (unsigned long long)now,
                   burst ? "burst" : "leak", (unsigned long long)((uint64_t)held * chunk), (unsigned long long)allocated,
                   (unsigned long long)fails, phase);
            fflush(stdout);
            if (connected) {
                const char *keys[] = { "held_bytes", "fails", "phase" };
                int64_t vals[] = { (int64_t)((uint64_t)held * chunk), (int64_t)fails, phase };
                memgov_report(&mg, 0, 3, keys, vals);
            }
            report_at += 1000000000ull;
        }
        if (connected) memgov_wait(&mg, (unsigned)(interval / 1000000ull));
        else sleep_ns(interval);
    }
    for (int i = 0; i < held; ++i) free(chunks[i]);
    printf("%s: done allocated_bytes=%llu fails=%llu\n", base, (unsigned long long)allocated, (unsigned long long)fails);
    memgov_disconnect(&mg);
    return 0;
}
