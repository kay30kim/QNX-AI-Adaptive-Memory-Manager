/*
 * cluster - demo "instrument cluster" renderer, the critical process.
 *
 * Every frame (60 fps by default) it allocates a frame buffer, draws into every byte, checksums it
 * and frees it, the way a renderer recycling surfaces would. A frame is missed when its buffer
 * cannot be allocated (the system ran out of RAM) or when it ends after its deadline.
 * With --prealloc N it allocates and touches N frame buffers at start, before any other workload
 * may take memory, and renders into them in turn: its working set is protected by construction,
 * no allocation happens per frame (prealloc_ok=0 in the reports if that first allocation failed).
 *
 * Usage: cluster [--fps N] [--frame-mib N] [--seconds N] [--prio N] [--prealloc N]
 * Prints "@@C key=value ..." once per second and reports the same counters to memgov.
 */
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../libmemgov/libmemgov.h"

static volatile sig_atomic_t running = 1;
static void on_stop(int sig) { (void)sig; running = 0; }

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

int main(int argc, char **argv) {
    unsigned fps = 60, frame_mib = 4, seconds = 0, prealloc = 0;
    int prio = 20;
    for (int i = 1; i + 1 < argc; i += 2) {
        if (strcmp(argv[i], "--fps") == 0) fps = (unsigned)atoi(argv[i + 1]);
        else if (strcmp(argv[i], "--frame-mib") == 0) frame_mib = (unsigned)atoi(argv[i + 1]);
        else if (strcmp(argv[i], "--seconds") == 0) seconds = (unsigned)atoi(argv[i + 1]);
        else if (strcmp(argv[i], "--prio") == 0) prio = atoi(argv[i + 1]);
        else if (strcmp(argv[i], "--prealloc") == 0) prealloc = (unsigned)atoi(argv[i + 1]);
        else { fprintf(stderr, "usage: cluster [--fps N] [--frame-mib N] [--seconds N] [--prio N] [--prealloc N]\n"); return 2; }
    }
    if (fps == 0 || fps > 240 || frame_mib == 0 || frame_mib > 64 || prealloc > 8) { fprintf(stderr, "cluster: invalid fps, frame size or prealloc\n"); return 2; }
    signal(SIGTERM, on_stop);
    signal(SIGINT, on_stop);
    struct sched_param sp = { .sched_priority = prio };
    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) != 0) fprintf(stderr, "cluster: cannot use priority %d\n", prio);

    memgov_client_t mg;
    int connected = memgov_connect(&mg, "cluster") == 0;
    printf("cluster: %u fps, %u MiB frames, memgov %s\n", fps, frame_mib, connected ? "connected" : "not running");
    fflush(stdout);

    const size_t size = (size_t)frame_mib * 1024 * 1024;
    unsigned char *pool[8] = { 0 };
    int prealloc_ok = 1;
    for (unsigned k = 0; k < prealloc; ++k) {
        pool[k] = malloc(size);
        if (!pool[k]) { prealloc_ok = 0; break; }
        memset(pool[k], 0, size);
    }
    if (prealloc) { printf("cluster: %u frame buffers preallocated%s\n", prealloc, prealloc_ok ? "" : " FAILED"); fflush(stdout); }
    const uint64_t period = 1000000000ull / fps;
    uint64_t start = now_ns(), next = start + period, report_at = start + 1000000000ull;
    uint64_t frames = 0, missed = 0, alloc_fail = 0, late = 0, worst_ns = 0, checksum = 0;
    uint64_t sec_frames = 0, sec_missed = 0;
    while (running && (!seconds || now_ns() - start < (uint64_t)seconds * 1000000000ull)) {
        uint64_t t0 = now_ns();
        unsigned char *buf = prealloc && prealloc_ok ? pool[frames % prealloc] : prealloc ? NULL : malloc(size);
        if (!buf) {
            alloc_fail++;
            missed++;
            sec_missed++;
        } else {
            memset(buf, (int)(frames & 0xff), size);
            for (size_t k = 0; k < size; k += 4096) checksum += buf[k];
            if (!prealloc) free(buf);
            uint64_t t1 = now_ns();
            if (t1 - t0 > worst_ns) worst_ns = t1 - t0;
            if (t1 > next) { late++; missed++; sec_missed++; }
        }
        frames++;
        sec_frames++;
        if (connected) {
            int level = memgov_wait(&mg, 0);
            if (level >= 0) printf("cluster: memgov level %d\n", level);
        }
        uint64_t now = now_ns();
        if (now >= report_at) {
            printf("@@C t_ns=%llu frames=%llu missed=%llu alloc_fail=%llu late=%llu worst_us=%llu sec_frames=%llu sec_missed=%llu prealloc_ok=%d\n",
                   (unsigned long long)now, (unsigned long long)frames, (unsigned long long)missed, (unsigned long long)alloc_fail,
                   (unsigned long long)late, (unsigned long long)(worst_ns / 1000), (unsigned long long)sec_frames, (unsigned long long)sec_missed,
                   prealloc ? prealloc_ok : 1);
            fflush(stdout);
            if (connected) {
                const char *keys[] = { "frames", "missed", "alloc_fail", "late", "worst_us", "sec_missed" };
                int64_t vals[] = { (int64_t)frames, (int64_t)missed, (int64_t)alloc_fail, (int64_t)late, (int64_t)(worst_ns / 1000), (int64_t)sec_missed };
                memgov_report(&mg, 0, 6, keys, vals);
            }
            sec_frames = sec_missed = 0;
            worst_ns = 0;
            report_at += 1000000000ull;
        }
        struct timespec ts = { (time_t)(next / 1000000000ull), (long)(next % 1000000000ull) };
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
        next += period;
        if (now_ns() > next + period) next = now_ns() + period;   /* fell far behind: resynchronise */
    }
    printf("cluster: done frames=%llu missed=%llu alloc_fail=%llu late=%llu checksum=%llu\n", (unsigned long long)frames,
           (unsigned long long)missed, (unsigned long long)alloc_fail, (unsigned long long)late, (unsigned long long)checksum);
    for (unsigned k = 0; k < prealloc; ++k) free(pool[k]);
    memgov_disconnect(&mg);
    return 0;
}
