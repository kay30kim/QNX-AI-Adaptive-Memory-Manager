/* Reproducible requests, bounded payload memory and runtime telemetry. */
#define _POSIX_C_SOURCE 200809L
#ifdef __QNXNTO__
#define _QNX_SOURCE 1
#endif
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>
#include "telemetry.h"
#include "bounded_cache.h"
#include "memgov_cache.h"
#include "mt19937.h"

static volatile sig_atomic_t stop_requested;
static void request_stop(int signal_number) { (void)signal_number; stop_requested = 1; }

typedef struct {
    const char *pattern, *mode, *run_id;
    uint32_t pool_blocks, cache_bytes, seed, requests, keys, bytes, interval_ms;
    uint32_t sample_every, health_window;
    bool trace, trace_only, metrics_csv, memgov, live_cache;
} options_t;

static void usage(void) {
    puts("Usage: memory_workload [options]\n"
        "  --pattern steady|burst|ramp  (default steady)\n"
        "  --mode baseline|pool|cache  (default baseline)\n"
        "  --memgov                    (QNX cache mode: follow budget/reclaim; mmap payloads)\n"
        "  --live-cache                (flushed @@CACHE progress for the dashboard)\n"
        "  --health-window N           (10..1000 recent requests; default 10; reports every 10)\n"
        "  --pool-blocks N             (1..4096 total blocks; default 8)\n"
        "  --cache-bytes N             (0..4294967295; default 524288)\n"
        "  --seed N                    (0..4294967295; default 42)\n"
        "  --requests N                (1..1000000; default 1000)\n"
        "  --keys N                    (1..1000000; default 64)\n"
        "  --bytes N                   (1..16777216; default 65536)\n"
        "  --interval-ms N             (0..1000; default 10; 0 = unpaced)\n"
        "  --trace                     (request CSV on stdout, summary on stderr)\n"
        "  --trace-only                (CSV only; no allocation/sleep)\n"
        "  --metrics-csv               (window + summary telemetry CSV after run)\n"
        "  --sample-every N            (1..1000000 requests/window; default 100)\n"
        "  --run-id ID                 (1..64 letters/digits/underscore/hyphen)\n"
        "  --help\n"
        "Patterns change scheduled spacing, not buffer size.\n"
        "Same options reproduce requests, not measured timing or OS memory.");
}

static bool number(const char* text, uint32_t low, uint32_t high, uint32_t *out) {
    if (!*text) return false;
    uint64_t value = 0;
    for (const char* p = text; *p; ++p) {
        if (*p < '0' || *p > '9') return false;
        value = value * 10 + (unsigned)(*p - '0');
        if (value > high) return false;
    }
    if (value < low) return false;
    *out = (uint32_t)value;
    return true;
}

// Defined byte order makes this fingerprint independent of host endianness.
static uint64_t hash_value(uint64_t hash, uint64_t value) {
    for (unsigned i = 0; i < 8; ++i) {
        hash ^= (value >> (8 * i)) & 255;
        hash *= UINT64_C(1099511628211);
    }
    return hash;
}

static uint64_t compute_result(uint32_t key, unsigned char* raw, size_t bytes) {
    volatile unsigned char* block = raw;
    uint64_t sum = 0;
    for (size_t j = 0; j < bytes; ++j) {
        block[j] = (unsigned char)((key + j) & 255);
        sum += block[j];
    }
    return sum;
}

static int parse_options(options_t *o, int argc, char **argv) {
    for (int i = 1; i < argc; ++i) {
        const char* arg = argv[i];
        if (!strcmp(arg, "--help")) { usage(); exit(0); }
        if (!strcmp(arg, "--trace")) { o->trace = true; continue; }
        if (!strcmp(arg, "--trace-only")) { o->trace = o->trace_only = true; continue; }
        if (!strcmp(arg, "--metrics-csv")) { o->metrics_csv = true; continue; }
        if (!strcmp(arg, "--memgov")) { o->memgov = true; continue; }
        if (!strcmp(arg, "--live-cache")) { o->live_cache = true; continue; }
        if (i + 1 >= argc) { fprintf(stderr, "Missing value: %s\n", arg); return 2; }
        const char* value = argv[++i];
        bool valid = false;
        if (!strcmp(arg, "--pattern")) {
            valid = !strcmp(value, "steady") || !strcmp(value, "burst") || !strcmp(value, "ramp");
            o->pattern = value;
        } else if (!strcmp(arg, "--mode")) {
            valid = !strcmp(value, "baseline") || !strcmp(value, "pool") || !strcmp(value, "cache");
            o->mode = value;
        } else if (!strcmp(arg, "--pool-blocks")) valid = number(value, 1, 4096, &o->pool_blocks);
        else if (!strcmp(arg, "--cache-bytes")) valid = number(value, 0, UINT32_MAX, &o->cache_bytes);
        else if (!strcmp(arg, "--seed")) valid = number(value, 0, UINT32_MAX, &o->seed);
        else if (!strcmp(arg, "--requests")) valid = number(value, 1, 1000000, &o->requests);
        else if (!strcmp(arg, "--keys")) valid = number(value, 1, 1000000, &o->keys);
        else if (!strcmp(arg, "--bytes")) valid = number(value, 1, 16777216, &o->bytes);
        else if (!strcmp(arg, "--interval-ms")) valid = number(value, 0, 1000, &o->interval_ms);
        else if (!strcmp(arg, "--sample-every")) valid = number(value, 1, 1000000, &o->sample_every);
        else if (!strcmp(arg, "--health-window")) valid = number(value, 10, 1000, &o->health_window);
        else if (!strcmp(arg, "--run-id")) {
            valid = strlen(value) > 0 && strlen(value) <= 64 &&
                strspn(value, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") == strlen(value);
            o->run_id = value;
        }
        if (!valid) { fprintf(stderr, "Invalid option/value: %s %s (see --help)\n", arg, value); return 2; }
    }
    if (o->live_cache && (strcmp(o->mode, "cache") || o->trace || o->metrics_csv)) {
        fprintf(stderr, "--live-cache requires cache mode without trace/metrics CSV.\n"); return 2;
    }
    if (o->memgov && (strcmp(o->mode, "cache") || o->trace_only || o->metrics_csv)) {
        fprintf(stderr, "--memgov requires --mode cache; trace-only and historical metrics CSV are unsupported.\n"); return 2;
    }
#ifndef __QNXNTO__
    if (o->memgov) { fprintf(stderr, "--memgov requires QNX.\n"); return 2; }
#endif
    if (o->metrics_csv && o->trace) {
        fprintf(stderr, "--metrics-csv cannot be combined with --trace or --trace-only.\n"); return 2;
    }
    return 0;
}

typedef struct {
    options_t options;
    buffer_pool_t pool;
    bounded_cache_t cache;
    bool use_pool, use_cache;
    telemetry_sample_t *samples;
    size_t sample_count, health_begin;
    telemetry_workspace_t sorting;
    uint64_t completed, request_failures, checksum, sequence_hash, peak_owned;
#ifdef __QNXNTO__
    memgov_cache_t governor;
    bool governor_started;
#endif
} workload_t;

static uint64_t clock_ns(clockid_t clock) {
    struct timespec now;
    clock_gettime(clock, &now);
    return (uint64_t)now.tv_sec * 1000000000 + now.tv_nsec;
}

static void poll_governor(workload_t *run) {
#ifdef __QNXNTO__
    if (run->governor_started) memgov_cache_poll(&run->governor, &run->cache, false);
#else
    (void)run;
#endif
}

static void wait_for_request(workload_t *run, uint64_t target_ns) {
    /* Short absolute waits keep pacing and Ctrl+C responsive. */
    uint64_t now;
    while (!stop_requested && (now = clock_ns(CLOCK_MONOTONIC)) < target_ns) {
        poll_governor(run);
        uint64_t wake = target_ns < now + 10000000 ? target_ns : now + 10000000;
        struct timespec deadline = {(time_t)(wake / 1000000000), (long)(wake % 1000000000)};
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &deadline, NULL);
    }
}

static void emit_live(workload_t *run, const char *state) {
    const options_t *o = &run->options;
    if (!o->live_cache) return;
    bool connected = false;
    uint64_t released = 0;
#ifdef __QNXNTO__
    if (run->governor_started) {
        connected = run->governor.connected;
        released = run->governor.released_bytes;
    }
#endif
    buffer_stats_t s = cache_stats(&run->cache);
    printf("@@CACHE state=%s managed=%d connected=%d requested=%u capacity=%zu owned=%" PRIu64
           " peak=%" PRIu64 " hits=%" PRIu64 " misses=%" PRIu64 " completed=%" PRIu64
           " total=%u released=%" PRIu64 " sequence=%016" PRIx64 " checksum=%" PRIu64 "\n",
           state, o->memgov, connected, o->cache_bytes, cache_capacity(&run->cache),
           s.live_bytes + s.retained_bytes, run->peak_owned, s.cache_hits, s.cache_misses,
           run->completed, o->requests, released, run->sequence_hash, run->checksum);
    fflush(stdout);
#ifdef __QNXNTO__
    if (run->governor_started && run->sample_count > run->health_begin) {
        /* Compute percentiles from raw recent samples, using reserved space. */
        telemetry_stats_t window;
        if (telemetry_recent(run->samples, run->sample_count, o->health_window, &run->sorting, &window)) {
            memgov_cache_health(&run->governor, run->completed, run->request_failures,
                                window.p99_ns / 1000, (uint64_t)(window.throughput * 1000), cache_capacity(&run->cache));
        }
        run->health_begin = run->sample_count;
    }
#endif
}

static bool run_request(workload_t *run, uint32_t key, uint64_t start, uint64_t scheduled_us,
                        buffer_stats_t *memory) {
    uint32_t bytes = run->options.bytes;
    uint64_t begin = clock_ns(CLOCK_MONOTONIC) - start, result = 0;
    uint64_t peak_live, peak_owned;
    bool success;
    if (run->use_cache) {
        success = cache_get(&run->cache, key, &result, compute_result);
        if (run->options.memgov) pool_trim_idle(&run->cache.pool);
        *memory = cache_stats(&run->cache);
        peak_live = run->cache.peak_live;
        peak_owned = run->cache.peak_owned;
    } else {
        unsigned char *block;
        if (run->use_pool) {
            block = pool_acquire(&run->pool);
            *memory = run->pool.stats;
        } else {
            ++memory->allocation_calls;
            block = malloc(bytes);
            if (block) {
                ++memory->allocations;
                memory->allocated_bytes += bytes;
                memory->live_bytes += bytes;
            } else ++memory->allocation_failures;
        }
        peak_live = memory->live_bytes;
        peak_owned = peak_live + memory->retained_bytes;
        success = block != NULL;
        if (block) {
            result = compute_result(key, block, bytes);
            if (run->use_pool) {
                success = pool_release(&run->pool, block);
                *memory = run->pool.stats;
            } else {
                free(block);
                ++memory->frees;
                memory->live_bytes -= bytes;
            }
        }
    }
    uint64_t end = clock_ns(CLOCK_MONOTONIC) - start;
    run->samples[run->sample_count++] = (telemetry_sample_t){
        end, end - begin, begin > scheduled_us * 1000 ? begin - scheduled_us * 1000 : 0,
        success, *memory, peak_live, peak_owned
    };
    if (success) {
        ++run->completed;
        run->checksum += result;
        if (peak_owned > run->peak_owned) run->peak_owned = peak_owned;
    } else ++run->request_failures;
    return success;
}

int main(int argc, char **argv) {
    workload_t run = {.options = {
        .pattern = "steady", .mode = "baseline", .pool_blocks = 8, .cache_bytes = 524288,
        .seed = 42, .requests = 1000, .keys = 64, .bytes = 65536, .interval_ms = 10,
        .sample_every = 100, .health_window = 10
    }, .sequence_hash = UINT64_C(14695981039346656037)};
    options_t *o = &run.options;
    int status = parse_options(o, argc, argv);
    if (status) return status;
    status = 1; /* Initialization/report errors take the common cleanup path. */
    char generated_id[65];
    snprintf(generated_id, sizeof generated_id, "qnx-%" PRIu64 "-%ld", clock_ns(CLOCK_REALTIME), (long)getpid());
    if (!o->run_id) o->run_id = generated_id;
    signal(SIGINT, request_stop);
    signal(SIGTERM, request_stop);
    if (!o->trace_only) {
        run.samples = malloc((size_t)o->requests * sizeof *run.samples);
        if (!run.samples) { fprintf(stderr, "Cannot allocate measurement storage.\n"); goto cleanup; }
        run.use_pool = !strcmp(o->mode, "pool");
        run.use_cache = !strcmp(o->mode, "cache");
        if (run.use_pool && !pool_init(&run.pool, o->bytes, o->pool_blocks, malloc, free)) {
            fprintf(stderr, "Cannot initialize buffer pool metadata.\n"); goto cleanup;
        }
        if (run.use_cache) {
            void *(*allocate)(size_t) = malloc;
            void (*deallocate)(void *) = free;
#ifdef __QNXNTO__
            if (o->memgov) { allocate = cache_map; deallocate = cache_unmap; }
#endif
            if (!cache_init(&run.cache, o->bytes, o->pool_blocks, o->cache_bytes, allocate, deallocate)) {
                fprintf(stderr, "Cannot initialize cache/pool metadata.\n"); goto cleanup;
            }
        }
        if (o->memgov && o->live_cache &&
            !telemetry_reserve(&run.sorting, o->requests < o->health_window ? o->requests : o->health_window)) {
            fprintf(stderr, "Cannot allocate health statistics storage.\n"); goto cleanup;
        }
    }
#ifdef __QNXNTO__
    if (o->memgov) {
        const char *name = strrchr(argv[0], '/');
        memgov_cache_init(&run.governor, &run.cache, name ? name + 1 : argv[0]);
        run.governor_started = true;
    }
#endif
    mt19937_t rng;
    mt19937_seed(&rng, o->seed);
    uint64_t scheduled_us = 0;
    uint32_t hot_keys = o->keys / 4 ? o->keys / 4 : 1;
    uint64_t start = clock_ns(CLOCK_MONOTONIC);
    bool allocation_failed = false;
    buffer_stats_t memory = {0};
    if (o->trace) puts("request_index,key,bytes,scheduled_us");
    for (uint32_t i = 0; i < o->requests && !stop_requested; ++i) {
        if (!o->trace_only) {
            wait_for_request(&run, start + scheduled_us * 1000);
            if (stop_requested) break;
            poll_governor(&run);
        }
        /* Same MT19937 and two draws per request as the original C++ version. */
        bool hot = mt19937_next(&rng) % 100 < 80;
        uint32_t key = mt19937_next(&rng) % (hot ? hot_keys : o->keys);
        run.sequence_hash = hash_value(run.sequence_hash, key);
        run.sequence_hash = hash_value(run.sequence_hash, o->bytes);
        run.sequence_hash = hash_value(run.sequence_hash, scheduled_us);
        if (!o->trace_only) {
            if (!run_request(&run, key, start, scheduled_us, &memory)) {
                if (run.use_cache) fprintf(stderr, "Cache request failed at request %u.\n", i);
                else fprintf(stderr, "Allocation failed: request=%u bytes=%u completed=%" PRIu64 "\n", i, o->bytes, run.completed);
                allocation_failed = true;
                break;
            }
            if (run.completed % 10 == 0) emit_live(&run, "running");
        }
        if (o->trace) printf("%u,%u,%u,%" PRIu64 "\n", i, key, o->bytes, scheduled_us);
        uint64_t gap_us = (uint64_t)o->interval_ms * 1000;
        if (!strcmp(o->pattern, "burst")) gap_us = i % 100 < 20 ? gap_us / 10 : gap_us * 2;
        else if (!strcmp(o->pattern, "ramp")) gap_us = gap_us * (10 - (uint64_t)i * 10 / o->requests) / 10;
        scheduled_us += gap_us;
    }
    uint64_t elapsed_ns = clock_ns(CLOCK_MONOTONIC) - start;
    emit_live(&run, allocation_failed ? "failed" : run.completed == o->requests ? "complete" : "interrupted");
#ifdef __QNXNTO__
    if (run.governor_started) memgov_cache_summary(&run.governor);
#endif
    /* Free payloads outside measured time; preserve runtime counters in samples. */
    size_t pool_bytes = run.use_pool ? pool_metadata(&run.pool) : run.use_cache ? pool_metadata(&run.cache.pool) : 0;
    size_t cache_bytes = run.use_cache ? cache_metadata(&run.cache) : 0;
    size_t effective = run.use_cache ? cache_capacity(&run.cache) : 0;
    uint64_t cleanup_frees = 0, post_cleanup_owned = 0;
    if (run.use_pool || run.use_cache) {
        buffer_pool_t *pool = run.use_pool ? &run.pool : &run.cache.pool;
        uint64_t before = pool->stats.frees;
        if (run.use_pool) pool_clear(pool);
        else cache_clear(&run.cache);
        cleanup_frees = pool->stats.frees - before;
        post_cleanup_owned = pool->stats.live_bytes + pool->stats.retained_bytes;
    }
    if (o->trace && fflush(stdout) != 0) { perror("trace output"); goto cleanup; }
    FILE *report = (o->trace || o->metrics_csv) ? stderr : stdout;
    fprintf(report, "mode=%s pattern=%s seed=%u requests=%u keys=%u bytes=%u interval_ms=%u\n",
            o->trace_only ? "trace-only" : o->mode, o->pattern, o->seed, o->requests, o->keys, o->bytes, o->interval_ms);
    fprintf(report, "sequence_hash=%016" PRIx64 " completed=%" PRIu64 " allocations=%" PRIu64 " result_checksum=%" PRIu64 "\n",
            run.sequence_hash, run.completed, memory.allocations, run.checksum);
    if (!o->trace_only) {
        const char *state = allocation_failed ? (memory.pool_exhaustions ? "pool_exhausted" : "allocation_failed") :
                            run.completed == o->requests ? "complete" : "interrupted";
        telemetry_stats_t stats;
        if (!telemetry_reserve(&run.sorting, run.sample_count) ||
            !telemetry_summarize(run.samples, 0, run.sample_count, 0, elapsed_ns, &run.sorting, &stats)) {
            fprintf(stderr, "Cannot allocate statistics storage.\n"); goto cleanup;
        }
        fprintf(report, "elapsed_seconds=%.6f (includes pacing%s)\n", elapsed_ns / 1e9, o->trace ? " and trace output" : "");
        fprintf(report, "run_id=%s status=%s frees=%" PRIu64 " allocation_failures=%" PRIu64
                " recovered_allocations=%" PRIu64 " request_failures=%" PRIu64 "\n"
                "latency_p99_us=%.3f throughput_rps=%.3f live_buffer_bytes=%" PRIu64
                " peak_live_buffer_bytes=%" PRIu64 " retained_buffer_bytes=%" PRIu64 "\n",
                o->run_id, state, memory.frees, memory.allocation_failures, memory.recovered_allocations,
                run.request_failures, stats.p99_ns / 1000.0, stats.throughput,
                memory.live_bytes, stats.peak_live, memory.retained_bytes);
        fprintf(report, "pool_hits=%" PRIu64 " pool_misses=%" PRIu64 " pool_exhaustions=%" PRIu64
                " cleanup_frees=%" PRIu64 " post_cleanup_owned_bytes=%" PRIu64 "\n",
                memory.pool_hits, memory.pool_misses, memory.pool_exhaustions, cleanup_frees, post_cleanup_owned);
        if (run.use_cache) fprintf(report, "cache_hits=%" PRIu64 " cache_misses=%" PRIu64 " cache_evictions=%" PRIu64
                " cache_bypasses=%" PRIu64 " cache_bytes=%" PRIu64 " cache_effective_capacity_bytes=%zu\n",
                memory.cache_hits, memory.cache_misses, memory.cache_evictions, memory.cache_bypasses, memory.cache_bytes, effective);
        if (o->metrics_csv) {
            size_t storage = (size_t)o->requests * sizeof *run.samples;
            uint32_t blocks = (run.use_pool || run.use_cache) ? o->pool_blocks : 0;
            telemetry_csv_header(stdout);
            for (size_t begin = 0, window = 0; begin < run.sample_count; begin += o->sample_every, ++window) {
                size_t end = begin + o->sample_every;
                if (end > run.sample_count) end = run.sample_count;
                uint64_t from = begin ? run.samples[begin - 1].end_ns : 0, to = run.samples[end - 1].end_ns;
                telemetry_stats_t part;
                if (!telemetry_summarize(run.samples, begin, end, from, to, &run.sorting, &part)) goto cleanup;
                telemetry_csv_row(stdout, o->run_id, "window", state, o->pattern, o->seed, o->requests, o->keys,
                                  o->bytes, o->interval_ms, o->sample_every, window, from, to, &part, storage,
                                  run.sequence_hash, run.checksum, o->mode, blocks, pool_bytes, 0, 0,
                                  run.use_cache ? o->cache_bytes : 0, effective, cache_bytes);
            }
            telemetry_csv_row(stdout, o->run_id, "summary", state, o->pattern, o->seed, o->requests, o->keys,
                              o->bytes, o->interval_ms, o->sample_every, 0, 0, elapsed_ns, &stats, storage,
                              run.sequence_hash, run.checksum, o->mode, blocks, pool_bytes, cleanup_frees,
                              post_cleanup_owned, run.use_cache ? o->cache_bytes : 0, effective, cache_bytes);
        }
    }
    if (fflush(stdout) != 0 || ferror(stdout) || fflush(stderr) != 0 || ferror(stderr)) {
        fprintf(stderr, "Cannot write workload output.\n"); goto cleanup;
    }
    status = allocation_failed ? 1 : stop_requested && run.completed != o->requests ? 130 : 0;
cleanup:
#ifdef __QNXNTO__
    if (run.governor_started) memgov_cache_destroy(&run.governor);
#endif
    cache_destroy(&run.cache);
    pool_destroy(&run.pool);
    telemetry_destroy(&run.sorting);
    free(run.samples);
    return status;
}
