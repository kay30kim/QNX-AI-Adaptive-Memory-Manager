#ifndef QNX_WORKLOAD_TELEMETRY_H
#define QNX_WORKLOAD_TELEMETRY_H
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include "buffer_pool.h"

/* Payload counters exclude libc and measurement storage. */
typedef struct {
    uint64_t end_ns, service_ns, lateness_ns;
    bool success;
    buffer_stats_t memory;
    uint64_t peak_live, peak_owned;
} telemetry_sample_t;

typedef struct {
    uint64_t attempted, completed, failures;
    uint64_t p50_ns, p95_ns, p99_ns, max_ns, late_p99_ns;
    double elapsed_seconds, throughput;
    buffer_stats_t memory;
    uint64_t peak_live, peak_owned;
} telemetry_stats_t;

/* Reuse sorting space across health reports; no allocation in summarize. */
typedef struct { uint64_t *values; size_t capacity; } telemetry_workspace_t;

static inline bool telemetry_reserve(telemetry_workspace_t *work, size_t count) {
    if (count <= work->capacity) return true;
    if (count > SIZE_MAX / (2 * sizeof *work->values)) return false;
    uint64_t *values = realloc(work->values, count * 2 * sizeof *values);
    if (!values) return false;
    work->values = values;
    work->capacity = count;
    return true;
}
static inline void telemetry_destroy(telemetry_workspace_t *work) {
    free(work->values);
    *work = (telemetry_workspace_t){0};
}
static inline int telemetry_compare(const void *a, const void *b) {
    uint64_t left = *(const uint64_t *)a, right = *(const uint64_t *)b;
    return (left > right) - (left < right);
}
/* Nearest-rank percentile; values must already be sorted. */
static inline uint64_t telemetry_percentile(const uint64_t *values, size_t count, unsigned percent) {
    return count ? values[(count * percent + 99) / 100 - 1] : 0;
}

static inline bool telemetry_summarize(const telemetry_sample_t *samples, size_t begin, size_t end,
                                       uint64_t start_ns, uint64_t end_ns,
                                       telemetry_workspace_t *work, telemetry_stats_t *stats) {
    if (end < begin || end - begin > work->capacity || end_ns < start_ns) return false;
    *stats = (telemetry_stats_t){0};
    uint64_t *service = work->values;
    uint64_t *late = work->values ? work->values + work->capacity : NULL;
    stats->attempted = end - begin;
    for (size_t i = begin; i < end; ++i) {
        const telemetry_sample_t *sample = &samples[i];
        if (sample->peak_live > stats->peak_live) stats->peak_live = sample->peak_live;
        if (sample->peak_owned > stats->peak_owned) stats->peak_owned = sample->peak_owned;
        if (sample->success) {
            service[stats->completed] = sample->service_ns;
            late[stats->completed++] = sample->lateness_ns;
        } else ++stats->failures;
    }
    if (end > begin) {
        buffer_stats_t before = begin ? samples[begin - 1].memory : (buffer_stats_t){0};
        stats->memory = samples[end - 1].memory;
        stats->memory.allocation_calls -= before.allocation_calls;
        stats->memory.allocations -= before.allocations;
        stats->memory.frees -= before.frees;
        stats->memory.allocation_failures -= before.allocation_failures;
        stats->memory.recovered_allocations -= before.recovered_allocations;
        stats->memory.allocated_bytes -= before.allocated_bytes;
        stats->memory.pool_hits -= before.pool_hits;
        stats->memory.pool_misses -= before.pool_misses;
        stats->memory.pool_exhaustions -= before.pool_exhaustions;
        stats->memory.invalid_releases -= before.invalid_releases;
        stats->memory.cache_hits -= before.cache_hits;
        stats->memory.cache_misses -= before.cache_misses;
        stats->memory.cache_evictions -= before.cache_evictions;
        stats->memory.cache_bypasses -= before.cache_bypasses;
    }
    size_t count = stats->completed;
    if (count) {
        qsort(service, count, sizeof *service, telemetry_compare);
        qsort(late, count, sizeof *late, telemetry_compare);
        stats->max_ns = service[count - 1];
    }
    stats->p50_ns = telemetry_percentile(service, count, 50);
    stats->p95_ns = telemetry_percentile(service, count, 95);
    stats->p99_ns = telemetry_percentile(service, count, 99);
    stats->late_p99_ns = telemetry_percentile(late, count, 99);
    stats->elapsed_seconds = (end_ns - start_ns) / 1e9;
    stats->throughput = stats->elapsed_seconds > 0 ? count / stats->elapsed_seconds : 0;
    return true;
}

static inline bool telemetry_recent(const telemetry_sample_t *samples, size_t count, size_t window,
                                    telemetry_workspace_t *work, telemetry_stats_t *stats) {
    size_t begin = count > window ? count - window : 0;
    return telemetry_summarize(samples, begin, count, begin ? samples[begin - 1].end_ns : 0,
                               count ? samples[count - 1].end_ns : 0, work, stats);
}

static inline void telemetry_csv_header(FILE *out) {
    fputs("schema_version,run_id,row_type,status,mode,pattern,seed,configured_requests,keys,block_bytes,interval_ms,"
          "sample_every,window_index,start_ns,end_ns,attempted,completed,allocation_calls,allocations,frees,"
          "allocation_failures,allocated_bytes,live_buffer_bytes,peak_live_buffer_bytes,retained_buffer_bytes,"
          "measurement_storage_bytes,elapsed_seconds,throughput_rps,latency_p50_us,latency_p95_us,latency_p99_us,"
          "latency_max_us,start_lateness_p99_us,cache_hits,cache_misses,sequence_hash,result_checksum,"
          "pool_blocks,pool_capacity_bytes,pool_hits,pool_misses,pool_exhaustions,invalid_releases,"
          "request_failures,peak_owned_buffer_bytes,pool_metadata_bytes,cleanup_frees,post_cleanup_owned_bytes,"
          "cache_capacity_bytes,cache_effective_capacity_bytes,cache_bytes,cache_entries,cache_evictions,cache_bypasses,cache_metadata_bytes\n", out);
}

static inline void telemetry_csv_row(FILE *out, const char *run_id, const char *row_type, const char *status,
                                     const char *pattern, uint32_t seed, uint32_t requested, uint32_t keys,
                                     uint32_t bytes, uint32_t interval, uint32_t sample_every, size_t window,
                                     uint64_t start_ns, uint64_t end_ns, const telemetry_stats_t *stats, size_t storage,
                                     uint64_t sequence_hash, uint64_t checksum, const char *mode,
                                     uint32_t pool_blocks, size_t pool_metadata, uint64_t cleanup_frees,
                                     uint64_t post_cleanup_owned, uint64_t cache_capacity,
                                     uint64_t cache_effective, size_t cache_metadata) {
    const buffer_stats_t *m = &stats->memory;
    bool summary = !strcmp(row_type, "summary");
    fprintf(out, "3,%s,%s,%s,%s,%s,%u,%u,%u,%u,%u,%u,%zu,%" PRIu64 ",%" PRIu64 ",",
            run_id, row_type, status, mode, pattern, seed, requested, keys, bytes, interval,
            sample_every, window, start_ns, end_ns);
    fprintf(out, "%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",",
            stats->attempted, stats->completed, m->allocation_calls, m->allocations, m->frees, m->allocation_failures);
    fprintf(out, "%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%zu,%.9f,%.9f,",
            m->allocated_bytes, m->live_bytes, stats->peak_live, m->retained_bytes,
            storage, stats->elapsed_seconds, stats->throughput);
    /* Unavailable latency stays blank when no request succeeded. */
    if (stats->completed)
        fprintf(out, "%.9f,%.9f,%.9f,%.9f,%.9f", stats->p50_ns / 1000.0, stats->p95_ns / 1000.0,
                stats->p99_ns / 1000.0, stats->max_ns / 1000.0, stats->late_p99_ns / 1000.0);
    else fputs(",,,,", out);
    fputc(',', out);
    if (!strcmp(mode, "cache")) fprintf(out, "%" PRIu64 ",%" PRIu64, m->cache_hits, m->cache_misses);
    else fputc(',', out);
    fputc(',', out);
    if (summary) fprintf(out, "%" PRIx64 ",%" PRIu64, sequence_hash, checksum);
    else fputc(',', out);
    fprintf(out, ",%u,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%zu,",
            pool_blocks, (uint64_t)pool_blocks * bytes, m->pool_hits, m->pool_misses,
            m->pool_exhaustions, m->invalid_releases, stats->failures, stats->peak_owned, pool_metadata);
    if (summary) fprintf(out, "%" PRIu64 ",%" PRIu64, cleanup_frees, post_cleanup_owned);
    else fputc(',', out);
    fprintf(out, ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%zu\n",
            cache_capacity, cache_effective, m->cache_bytes, m->cache_entries,
            m->cache_evictions, m->cache_bypasses, cache_metadata);
}
#endif
