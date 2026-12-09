/*
 * memload - configurable test workload for memgov: one RAM-usage pattern per run.
 *
 * Installed under use-case names (the scenario battery copies it), for example:
 *   camera-pipeline   steady      ring of frame buffers, constantly recycled
 *   voice-assistant   periodic    small model resident, a large inference buffer on every wake word
 *   telemetry-logger  sawtooth    buffers records, flushes every period (slow, legitimate growth)
 *   browser           randomwalk  tabs open and close: usage wanders between base and peak
 *   map-updater       step        downloads a big map tile set once, holds it, releases it
 *   plugin-host       leak        a third-party plugin that never frees
 *   ipc-broker        shm-leak    leaks shared-memory objects instead of heap (outside RLIMIT_DATA)
 *
 * Patterns (sizes in MiB, times in seconds):
 *   steady      hold --base, recycle one chunk every --churn-ms
 *   periodic    hold --base; every --period-s add (--peak - --base) for --hold-s
 *   sawtooth    grow from --base at --rate MiB/s up to --peak, drop to --base, repeat
 *   randomwalk  every second move the target by up to --step toward a random point in [--base, --peak]
 *   step        after --start-s jump to --peak, hold --hold-s, drop to --base
 *   leak        grow at --rate MiB/s and never free
 *   shm-leak    like leak, but with shared-memory objects (shm_open + mmap MAP_SHARED)
 * With --cooperative 1 it subscribes to memgov and falls back to --base while the level is LOW or
 * CRITICAL. Failed allocations are counted and retried. Memory is touched, so it is real.
 *
 * Usage: memload --pattern <p> [--base-mib N] [--peak-mib N] [--rate-mib N] [--step-mib N]
 *                [--period-s N] [--hold-s N] [--start-s N] [--churn-ms N] [--chunk-mib N]
 *                [--cooperative 0|1] [--seed N] [--seconds N]
 * Prints "@@M key=value ..." once per second and reports the same counters to memgov.
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>

#include "../libmemgov/libmemgov.h"

#define MIN_CHUNKS 4096   /* chunk slots at least (8 GiB of 2 MiB chunks); more when the sizes need them */

enum { P_STEADY, P_PERIODIC, P_SAWTOOTH, P_RANDOMWALK, P_STEP, P_LEAK, P_SHM_LEAK };
static const char *const pattern_names[] = { "steady", "periodic", "sawtooth", "randomwalk", "step", "leak", "shm-leak" };

static volatile sig_atomic_t running = 1;
static void on_stop(int sig) { (void)sig; running = 0; }

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void **chunks;
static int max_chunks;
static int held;
static size_t chunk;
static int use_shm;
static unsigned shm_seq;
static uint64_t fails, allocs, frees;

/* One chunk: heap memory, or an anonymous shared-memory object (unlinked at once, so it is freed
 * when unmapped or when the process exits, even after SIGKILL). */
static int grow_one(void) {
    if (held >= max_chunks) return 0;
    void *p = NULL;
    if (use_shm) {
        char name[64];
        snprintf(name, sizeof name, "/memload-%d-%u", (int)getpid(), shm_seq++);
        int fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
        if (fd != -1) {
            shm_unlink(name);
            if (ftruncate(fd, (off_t)chunk) == 0) {
                p = mmap(NULL, chunk, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
                if (p == MAP_FAILED) p = NULL;
            }
            close(fd);
        }
    } else {
        p = malloc(chunk);
    }
    if (!p) { fails++; return 0; }
    memset(p, 0x6b, chunk);
    chunks[held++] = p;
    allocs++;
    return 1;
}

static void shrink_one(void) {
    if (!held) return;
    void *p = chunks[--held];
    if (use_shm) munmap(p, chunk); else free(p);
    frees++;
}

static unsigned lcg(unsigned *s) { *s = *s * 1103515245u + 12345u; return (*s >> 16) & 0x7fff; }

int main(int argc, char **argv) {
    const char *base_name = strrchr(argv[0], '/');
    base_name = base_name ? base_name + 1 : argv[0];
    int pattern = -1, cooperative = 0;
    unsigned base_mib = 16, peak_mib = 128, rate_mib = 4, step_mib = 24, period_s = 10, hold_s = 3, start_s = 0;
    unsigned churn_ms = 33, chunk_mib = 2, seed = 1, seconds = 0;
    for (int i = 1; i + 1 < argc; i += 2) {
        const char *k = argv[i], *v = argv[i + 1];
        if (strcmp(k, "--pattern") == 0) {
            for (int p = 0; p < (int)(sizeof pattern_names / sizeof pattern_names[0]); ++p) if (strcmp(v, pattern_names[p]) == 0) pattern = p;
        }
        else if (strcmp(k, "--base-mib") == 0) base_mib = (unsigned)atoi(v);
        else if (strcmp(k, "--peak-mib") == 0) peak_mib = (unsigned)atoi(v);
        else if (strcmp(k, "--rate-mib") == 0) rate_mib = (unsigned)atoi(v);
        else if (strcmp(k, "--step-mib") == 0) step_mib = (unsigned)atoi(v);
        else if (strcmp(k, "--period-s") == 0) period_s = (unsigned)atoi(v);
        else if (strcmp(k, "--hold-s") == 0) hold_s = (unsigned)atoi(v);
        else if (strcmp(k, "--start-s") == 0) start_s = (unsigned)atoi(v);
        else if (strcmp(k, "--churn-ms") == 0) churn_ms = (unsigned)atoi(v);
        else if (strcmp(k, "--chunk-mib") == 0) chunk_mib = (unsigned)atoi(v);
        else if (strcmp(k, "--cooperative") == 0) cooperative = atoi(v);
        else if (strcmp(k, "--seed") == 0) seed = (unsigned)atoi(v);
        else if (strcmp(k, "--seconds") == 0) seconds = (unsigned)atoi(v);
        else pattern = -2;
    }
    /* the peak only matters to the patterns that go up and down */
    int uses_peak = pattern == P_PERIODIC || pattern == P_SAWTOOTH || pattern == P_RANDOMWALK || pattern == P_STEP;
    if (pattern < 0 || !chunk_mib || chunk_mib > 64 || (uses_peak && peak_mib < base_mib) || !period_s || !churn_ms) {
        fprintf(stderr, "usage: %s --pattern steady|periodic|sawtooth|randomwalk|step|leak|shm-leak [--base-mib N] [--peak-mib N] [--rate-mib N]\n"
                        "       [--step-mib N] [--period-s N] [--hold-s N] [--start-s N] [--churn-ms N] [--chunk-mib N] [--cooperative 0|1] [--seed N] [--seconds N]\n",
                base_name);
        return 2;
    }
    signal(SIGTERM, on_stop);
    signal(SIGINT, on_stop);
    chunk = (size_t)chunk_mib * 1024 * 1024;
    /* Room for the largest target the arguments allow (sizes scale with the target's RAM). */
    uint64_t most_mib = peak_mib > base_mib ? peak_mib : base_mib;
    if ((pattern == P_LEAK || pattern == P_SHM_LEAK) && seconds) most_mib = base_mib + (uint64_t)rate_mib * seconds;
    uint64_t slots = most_mib / chunk_mib + 2;
    max_chunks = slots > MIN_CHUNKS ? (slots > 1u << 24 ? 1 << 24 : (int)slots) : MIN_CHUNKS;
    chunks = calloc((size_t)max_chunks, sizeof *chunks);
    if (!chunks) { fprintf(stderr, "%s: no memory for %d chunk slots\n", base_name, max_chunks); return 1; }
    use_shm = pattern == P_SHM_LEAK;
    memgov_client_t mg;
    int connected = memgov_connect(&mg, base_name) == 0;
    int level = connected ? mg.level : 0;
    printf("%s: pattern %s, base %u MiB, peak %u MiB, rate %u MiB/s, cooperative %d, memgov %s\n", base_name, pattern_names[pattern],
           base_mib, peak_mib, rate_mib, cooperative, connected ? "connected" : "not running");
    fflush(stdout);

    const uint64_t S = 1000000000ull;
    uint64_t start = now_ns(), report_at = start + S, churn_at = start, walk_at = start;
    double grown_mib = 0;          /* sawtooth / leak: MiB the pattern wants above base */
    unsigned rng = seed ? seed : 1, walk_mib = base_mib;
    uint64_t last = start;
    while (running && (!seconds || now_ns() - start < (uint64_t)seconds * S)) {
        uint64_t now = now_ns();
        double dt = (double)(now - last) / 1e9;
        last = now;
        double t = (double)(now - start) / 1e9;
        unsigned target = base_mib;
        int active = t >= start_s;
        switch (pattern) {
        case P_STEADY: target = base_mib; break;
        case P_PERIODIC: {
            double phase = active ? (t - start_s) - period_s * (double)(unsigned)((t - start_s) / period_s) : -1;
            target = active && phase >= period_s - (double)hold_s - 0.0001 ? peak_mib : base_mib;   /* burst at the end of each period */
            break;
        }
        case P_SAWTOOTH:
            if (active) grown_mib += rate_mib * dt;
            if (base_mib + grown_mib >= peak_mib) grown_mib = 0;      /* flush */
            target = base_mib + (unsigned)grown_mib;
            break;
        case P_RANDOMWALK:
            if (now >= walk_at) {
                unsigned goal = base_mib + (peak_mib > base_mib ? lcg(&rng) % (peak_mib - base_mib + 1) : 0);
                if (goal > walk_mib) walk_mib += goal - walk_mib < step_mib ? goal - walk_mib : step_mib;
                else walk_mib -= walk_mib - goal < step_mib ? walk_mib - goal : step_mib;
                walk_at = now + S;
            }
            target = walk_mib;
            break;
        case P_STEP:
            target = active && t < start_s + hold_s ? peak_mib : base_mib;
            break;
        case P_LEAK:
        case P_SHM_LEAK:
            if (active) grown_mib += rate_mib * dt;
            target = base_mib + (unsigned)grown_mib;
            break;
        }
        if (cooperative && level >= MEMGOV_LEVEL_LOW && target > base_mib && pattern != P_LEAK && pattern != P_SHM_LEAK) target = base_mib;
        int want = (int)(target / chunk_mib);
        if (want > max_chunks) want = max_chunks;
        /* a step asks for everything at once; the others are bounded by their own rate */
        for (int k = 0; held < want && k < max_chunks; ++k) if (!grow_one()) break;
        while (held > want) shrink_one();
        if (pattern == P_STEADY && now >= churn_at && held) {    /* recycle one frame buffer */
            shrink_one();
            grow_one();
            churn_at = now + (uint64_t)churn_ms * 1000000ull;
        }
        now = now_ns();
        if (now >= report_at) {
            printf("@@M t_ns=%llu pattern=%s held_bytes=%llu target_bytes=%llu fails=%llu allocs=%llu frees=%llu level=%d\n",
                   (unsigned long long)now, pattern_names[pattern], (unsigned long long)((uint64_t)held * chunk),
                   (unsigned long long)((uint64_t)target * 1024 * 1024), (unsigned long long)fails, (unsigned long long)allocs,
                   (unsigned long long)frees, level);
            fflush(stdout);
            if (connected) {
                const char *keys[] = { "held_bytes", "target_bytes", "fails", "level" };
                int64_t vals[] = { (int64_t)((uint64_t)held * chunk), (int64_t)target * 1024 * 1024, (int64_t)fails, level };
                memgov_report(&mg, 0, 4, keys, vals);
            }
            report_at += S;
        }
        unsigned wait_ms = pattern == P_STEADY ? (churn_ms < 50 ? churn_ms : 50) : 50;
        int warned = connected ? memgov_wait(&mg, wait_ms) : -1;
        if (!connected) { struct timespec ts = { 0, (long)wait_ms * 1000000L }; nanosleep(&ts, NULL); }
        if (warned >= 0) level = warned;
    }
    while (held) shrink_one();
    printf("%s: done allocs=%llu frees=%llu fails=%llu\n", base_name, (unsigned long long)allocs, (unsigned long long)frees,
           (unsigned long long)fails);
    memgov_disconnect(&mg);
    return 0;
}
