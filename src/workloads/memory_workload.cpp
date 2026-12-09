// Sprint 3: reproducible requests and application-level runtime telemetry.
#define _POSIX_C_SOURCE 200809L
#ifdef __QNXNTO__
#define _QNX_SOURCE 1
#endif
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <thread>
#include <csignal>
#include <iostream>
#include <new>
#include <memory>
#include <unistd.h>
#include "telemetry.hpp"
#include "bounded_cache.hpp"
#include "memgov_cache.hpp"

static volatile std::sig_atomic_t stop_requested = 0;
static void request_stop(int) { stop_requested = 1; }

struct Options {
    const char* pattern = "steady";
    const char* mode = "baseline";
    uint32_t pool_blocks = 8;
    uint32_t cache_bytes = 524288;
    uint32_t seed = 42, requests = 1000, keys = 64, bytes = 65536, interval_ms = 10;
    bool trace = false, trace_only = false;
    bool metrics_csv = false;
    bool memgov = false;
    bool live_cache = false;
    uint32_t sample_every = 100;
    uint32_t health_window = 10;
    const char* run_id = nullptr;
};

static void usage() {
    std::puts("Usage: memory_workload [options]\n"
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

static bool number(const char* text, uint32_t low, uint32_t high, uint32_t& out) {
    if (!*text) return false;
    uint64_t value = 0;
    for (const char* p = text; *p; ++p) {
        if (*p < '0' || *p > '9') return false;
        value = value * 10 + static_cast<unsigned>(*p - '0');
        if (value > high) return false;
    }
    if (value < low) return false;
    out = static_cast<uint32_t>(value);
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
        block[j] = static_cast<unsigned char>((key + j) & 255);
        sum += block[j];
    }
    return sum;
}

int main(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; ++i) {
        const char* arg = argv[i];
        if (!std::strcmp(arg, "--help")) { usage(); return 0; }
        if (!std::strcmp(arg, "--trace")) { o.trace = true; continue; }
        if (!std::strcmp(arg, "--trace-only")) { o.trace = o.trace_only = true; continue; }
        if (!std::strcmp(arg, "--metrics-csv")) { o.metrics_csv = true; continue; }
        if (!std::strcmp(arg, "--memgov")) { o.memgov = true; continue; }
        if (!std::strcmp(arg, "--live-cache")) { o.live_cache = true; continue; }
        if (i + 1 >= argc) { std::fprintf(stderr, "Missing value: %s\n", arg); return 2; }
        const char* value = argv[++i];
        bool valid = false;
        if (!std::strcmp(arg, "--pattern")) {
            valid = !std::strcmp(value, "steady") || !std::strcmp(value, "burst") || !std::strcmp(value, "ramp");
            o.pattern = value;
        } else if (!std::strcmp(arg, "--mode")) {
            valid = !std::strcmp(value, "baseline") || !std::strcmp(value, "pool") || !std::strcmp(value, "cache");
            o.mode = value;
        } else if (!std::strcmp(arg, "--pool-blocks")) valid = number(value, 1, 4096, o.pool_blocks);
        else if (!std::strcmp(arg, "--cache-bytes")) valid = number(value, 0, UINT32_MAX, o.cache_bytes);
        else if (!std::strcmp(arg, "--seed")) valid = number(value, 0, UINT32_MAX, o.seed);
        else if (!std::strcmp(arg, "--requests")) valid = number(value, 1, 1000000, o.requests);
        else if (!std::strcmp(arg, "--keys")) valid = number(value, 1, 1000000, o.keys);
        else if (!std::strcmp(arg, "--bytes")) valid = number(value, 1, 16777216, o.bytes);
        else if (!std::strcmp(arg, "--interval-ms")) valid = number(value, 0, 1000, o.interval_ms);
        else if (!std::strcmp(arg, "--sample-every")) valid = number(value, 1, 1000000, o.sample_every);
        else if (!std::strcmp(arg, "--health-window")) valid = number(value, 10, 1000, o.health_window);
        else if (!std::strcmp(arg, "--run-id")) {
            valid = std::strlen(value) > 0 && std::strlen(value) <= 64 &&
                std::strspn(value, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") == std::strlen(value);
            o.run_id = value;
        }
        if (!valid) { std::fprintf(stderr, "Invalid option/value: %s %s (see --help)\n", arg, value); return 2; }
    }
    if (o.live_cache && (std::strcmp(o.mode, "cache") || o.trace || o.metrics_csv)) {
        std::fprintf(stderr, "--live-cache requires cache mode without trace/metrics CSV.\n"); return 2;
    }
    if (o.memgov && (std::strcmp(o.mode, "cache") || o.trace_only || o.metrics_csv)) {
        std::fprintf(stderr, "--memgov requires --mode cache; trace-only and historical metrics CSV are unsupported.\n"); return 2;
    }
#ifndef __QNXNTO__
    if (o.memgov) { std::fprintf(stderr, "--memgov requires QNX.\n"); return 2; }
#endif
    if (o.metrics_csv && o.trace) {
        std::fprintf(stderr, "--metrics-csv cannot be combined with --trace or --trace-only.\n"); return 2;
    }
    char generated_id[65];
    const auto epoch_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    std::snprintf(generated_id, sizeof generated_id, "qnx-%lld-%ld", static_cast<long long>(epoch_ns), static_cast<long>(getpid()));
    if (!o.run_id) o.run_id = generated_id;
    std::signal(SIGINT, request_stop);
    std::signal(SIGTERM, request_stop);
    std::vector<telemetry::Sample> samples;
    std::unique_ptr<runtime::BufferPool> pool;
    std::unique_ptr<runtime::BoundedCache> cache;
    runtime::BufferStats memory;
    try {
        if (!o.trace_only) {
            samples.reserve(o.requests);
            if (!std::strcmp(o.mode, "pool")) pool.reset(new runtime::BufferPool(o.bytes, o.pool_blocks));
            if (!std::strcmp(o.mode, "cache")) {
#ifdef __QNXNTO__
                if (o.memgov) cache.reset(new runtime::BoundedCache(o.bytes, o.pool_blocks, o.cache_bytes, runtime::cache_map, runtime::cache_unmap));
                else
#endif
                cache.reset(new runtime::BoundedCache(o.bytes, o.pool_blocks, o.cache_bytes));
            }
        }
    }
    catch (const std::bad_alloc&) { std::fprintf(stderr, "Cannot allocate measurement storage.\n"); return 1; }
    if (pool && !pool->valid()) { std::fprintf(stderr, "Cannot initialize buffer pool metadata.\n"); return 1; }
    if (cache && !cache->valid()) { std::fprintf(stderr, "Cannot initialize cache/pool metadata.\n"); return 1; }
#ifdef __QNXNTO__
    std::unique_ptr<runtime::MemgovCache> governor;
    const char* app_name = std::strrchr(argv[0], '/');
    app_name = app_name ? app_name + 1 : argv[0];
    if (o.memgov) governor.reset(new runtime::MemgovCache(*cache, cache->effective_capacity_bytes(), o.bytes, app_name));
#endif
    // mt19937 plus explicit modulo mapping is stable across standard libraries.
    std::mt19937 rng(o.seed);
    uint64_t scheduled_us = 0, sequence_hash = UINT64_C(14695981039346656037);
    uint64_t result_checksum = 0, completed = 0;
    const uint32_t hot_keys = o.keys / 4 ? o.keys / 4 : 1;
    const auto start = std::chrono::steady_clock::now();
    bool allocation_failed = false;
    uint64_t request_failures = 0;
    uint64_t live_peak_owned = 0;
    size_t health_begin = 0;
    auto emit_live = [&](const char* state) {
        if (!o.live_cache) return;
        bool connected = false;
        uint64_t released = 0;
#ifdef __QNXNTO__
        if (governor) { connected = governor->connected(); released = governor->released_bytes(); }
#endif
        const auto s = cache->stats();
        std::printf("@@CACHE state=%s managed=%d connected=%d requested=%u capacity=%zu owned=%llu peak=%llu hits=%llu misses=%llu completed=%llu total=%u released=%llu sequence=%016llx checksum=%llu\n",
            state, o.memgov, connected, o.cache_bytes, cache->effective_capacity_bytes(),
            static_cast<unsigned long long>(s.live_bytes + s.retained_bytes), static_cast<unsigned long long>(live_peak_owned),
            static_cast<unsigned long long>(s.cache_hits), static_cast<unsigned long long>(s.cache_misses),
            static_cast<unsigned long long>(completed), o.requests, static_cast<unsigned long long>(released),
            static_cast<unsigned long long>(sequence_hash), static_cast<unsigned long long>(result_checksum));
        std::fflush(stdout);
#ifdef __QNXNTO__
        if (governor && samples.size() > health_begin) {
            // Recompute the actual percentile from raw requests, not an average
            // of interval percentiles. Report frequency stays at ten requests.
            const auto window = telemetry::recent(samples, o.health_window);
            governor->health(completed, request_failures, window.p99_ns / 1000,
                             static_cast<uint64_t>(window.throughput * 1000), cache->effective_capacity_bytes());
            health_begin = samples.size();
        }
#else
        (void)health_begin;
#endif
    };
    if (o.trace) std::puts("request_index,key,bytes,scheduled_us");
    for (uint32_t i = 0; i < o.requests; ++i) {
        if (stop_requested) break;
        if (!o.trace_only) {
            // Short waits keep Ctrl+C responsive even during burst quiet periods.
            const auto target = start + std::chrono::microseconds(scheduled_us);
            while (!stop_requested && std::chrono::steady_clock::now() < target) {
#ifdef __QNXNTO__
                if (governor) governor->poll(*cache);
#endif
                std::this_thread::sleep_until(std::min(target, std::chrono::steady_clock::now() + std::chrono::milliseconds(10)));
            }
            if (stop_requested) break;
#ifdef __QNXNTO__
            if (governor) governor->poll(*cache);
#endif
        }
        // 80% target the first quarter of keys, providing reuse for future caches.
        const bool hot = rng() % 100 < 80;
        const uint32_t key = rng() % (hot ? hot_keys : o.keys);
        sequence_hash = hash_value(sequence_hash, key);
        sequence_hash = hash_value(sequence_hash, o.bytes);
        sequence_hash = hash_value(sequence_hash, scheduled_us);
        if (!o.trace_only) {
            const auto request_start = std::chrono::steady_clock::now();
            const uint64_t start_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(request_start - start).count();
            if (cache) {
                uint64_t result = 0;
                const bool success = cache->get_or_compute(key, result, compute_result);
                if (o.memgov) cache->trim_idle();
                memory = cache->stats();
                const uint64_t end_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
                samples.push_back({end_ns, end_ns - start_ns, start_ns > scheduled_us * 1000 ? start_ns - scheduled_us * 1000 : 0,
                    success, memory, cache->request_peak_live(), cache->request_peak_owned()});
                if (!success) { ++request_failures; std::fprintf(stderr, "Cache request failed at request %u.\n", i); allocation_failed = true; break; }
                result_checksum += result;
            } else {
                unsigned char* raw;
                if (pool) {
                    raw = pool->acquire();
                    memory = pool->stats();
                } else {
                    ++memory.allocation_calls;
                    raw = static_cast<unsigned char*>(std::malloc(o.bytes));
                    if (raw) {
                        ++memory.allocations;
                        memory.allocated_bytes += o.bytes;
                        memory.live_bytes += o.bytes;
                    } else ++memory.allocation_failures;
                }
                volatile unsigned char* block = raw;
                const uint64_t live_peak = memory.live_bytes;
                const uint64_t owned_peak = memory.live_bytes + memory.retained_bytes;
                if (!block) {
                    ++request_failures;
                    std::fprintf(stderr, "Allocation failed: request=%u bytes=%u completed=%llu\n",
                        i, o.bytes, static_cast<unsigned long long>(completed));
                    const uint64_t end_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
                    samples.push_back({end_ns, end_ns - start_ns, start_ns > scheduled_us * 1000 ? start_ns - scheduled_us * 1000 : 0, false, memory, live_peak, owned_peak});
                    allocation_failed = true;
                    break;
                }
                // Results depend only on key/size; caching can preserve the same result.
                const uint64_t sum = compute_result(key, raw, o.bytes);
                result_checksum += sum;
                if (pool) {
                    if (!pool->release(raw)) { std::fprintf(stderr, "Internal error: invalid buffer return.\n"); return 1; }
                    memory = pool->stats();
                } else {
                    std::free(raw);
                    ++memory.frees;
                    memory.live_bytes -= o.bytes;
                }
                const uint64_t end_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
                samples.push_back({end_ns, end_ns - start_ns, start_ns > scheduled_us * 1000 ? start_ns - scheduled_us * 1000 : 0, true, memory, live_peak, owned_peak});
            }
            ++completed;
            if (cache) live_peak_owned = std::max(live_peak_owned, cache->request_peak_owned());
            if (completed % 10 == 0) emit_live("running");
        }
        if (o.trace) std::printf("%u,%u,%u,%llu\n", i, key, o.bytes,
            static_cast<unsigned long long>(scheduled_us));
        uint64_t gap_us = static_cast<uint64_t>(o.interval_ms) * 1000;
        if (!std::strcmp(o.pattern, "burst")) gap_us = i % 100 < 20 ? gap_us / 10 : gap_us * 2;
        else if (!std::strcmp(o.pattern, "ramp")) {
            const uint64_t phase = static_cast<uint64_t>(i) * 10 / o.requests;
            gap_us = gap_us * (10 - phase) / 10;
        }
        scheduled_us += gap_us;
    }
    const uint64_t elapsed_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
    const double elapsed = elapsed_ns / 1e9;
    emit_live(allocation_failed ? "failed" : completed == o.requests ? "complete" : "interrupted");
#ifdef __QNXNTO__
    if (governor) governor->summary();
#endif
    // Capture runtime retention in samples, then free idle buffers. Cleanup is
    // outside measured service/run time and reported separately from runtime frees.
    uint64_t cleanup_frees = 0, post_cleanup_owned = 0;
    const size_t pool_metadata = pool ? pool->metadata_bytes() : (cache ? cache->pool_metadata_bytes() : 0);
    const size_t cache_metadata = cache ? cache->metadata_bytes() : 0;
    const size_t cache_effective = cache ? cache->effective_capacity_bytes() : 0;
    if (pool) {
        const uint64_t before = pool->stats().frees;
        pool->clear();
        cleanup_frees = pool->stats().frees - before;
        post_cleanup_owned = pool->stats().live_bytes + pool->stats().retained_bytes;
    }
    if (cache) {
        const uint64_t before = cache->stats().frees;
        cache->clear();
        cleanup_frees = cache->stats().frees - before;
        post_cleanup_owned = cache->stats().live_bytes + cache->stats().retained_bytes;
    }
    // SSH/serial captures may merge both streams. Flush the final trace row before the summary.
    if (o.trace && std::fflush(stdout) != 0) { std::perror("trace output"); return 1; }
    FILE* report = (o.trace || o.metrics_csv) ? stderr : stdout;
    std::fprintf(report, "mode=%s pattern=%s seed=%u requests=%u keys=%u bytes=%u interval_ms=%u\n",
        o.trace_only ? "trace-only" : o.mode, o.pattern, o.seed, o.requests, o.keys, o.bytes, o.interval_ms);
    std::fprintf(report, "sequence_hash=%016llx completed=%llu allocations=%llu result_checksum=%llu\n",
        static_cast<unsigned long long>(sequence_hash), static_cast<unsigned long long>(completed),
        static_cast<unsigned long long>(memory.allocations), static_cast<unsigned long long>(result_checksum));
    if (!o.trace_only) std::fprintf(report, "elapsed_seconds=%.6f (includes pacing%s)\n", elapsed,
        o.trace ? " and trace output" : "");
    if (!o.trace_only) {
        const char* status = allocation_failed ? (memory.pool_exhaustions ? "pool_exhausted" : "allocation_failed") : (completed == o.requests ? "complete" : "interrupted");
        try {
            const auto stats = telemetry::summarize(samples, 0, samples.size(), 0, elapsed_ns);
            std::fprintf(report, "run_id=%s status=%s frees=%llu allocation_failures=%llu recovered_allocations=%llu request_failures=%llu\n"
                "latency_p99_us=%.3f throughput_rps=%.3f live_buffer_bytes=%llu peak_live_buffer_bytes=%llu retained_buffer_bytes=%llu\n",
                o.run_id, status, static_cast<unsigned long long>(memory.frees), static_cast<unsigned long long>(memory.allocation_failures),
                static_cast<unsigned long long>(memory.recovered_allocations), static_cast<unsigned long long>(request_failures),
                stats.p99_ns / 1000.0, stats.throughput, static_cast<unsigned long long>(memory.live_bytes),
                static_cast<unsigned long long>(stats.peak_live), static_cast<unsigned long long>(memory.retained_bytes));
            std::fprintf(report, "pool_hits=%llu pool_misses=%llu pool_exhaustions=%llu cleanup_frees=%llu post_cleanup_owned_bytes=%llu\n",
                static_cast<unsigned long long>(memory.pool_hits), static_cast<unsigned long long>(memory.pool_misses),
                static_cast<unsigned long long>(memory.pool_exhaustions), static_cast<unsigned long long>(cleanup_frees),
                static_cast<unsigned long long>(post_cleanup_owned));
            if (cache) std::fprintf(report, "cache_hits=%llu cache_misses=%llu cache_evictions=%llu cache_bypasses=%llu cache_bytes=%llu cache_effective_capacity_bytes=%llu\n",
                static_cast<unsigned long long>(memory.cache_hits), static_cast<unsigned long long>(memory.cache_misses),
                static_cast<unsigned long long>(memory.cache_evictions), static_cast<unsigned long long>(memory.cache_bypasses),
                static_cast<unsigned long long>(memory.cache_bytes), static_cast<unsigned long long>(cache_effective));
            if (o.metrics_csv) {
                telemetry::csv_header(std::cout);
                for (size_t begin = 0, window = 0; begin < samples.size(); begin += o.sample_every, ++window) {
                    const size_t end = std::min(samples.size(), begin + o.sample_every);
                    const uint64_t from = begin ? samples[begin - 1].end_ns : 0;
                    const uint64_t to = samples[end - 1].end_ns;
                    const auto part = telemetry::summarize(samples, begin, end, from, to);
                    telemetry::csv_row(std::cout, o.run_id, "window", status, o.pattern, o.seed, o.requests, o.keys,
                        o.bytes, o.interval_ms, o.sample_every, window, from, to, part,
                        samples.capacity() * sizeof(telemetry::Sample), sequence_hash, result_checksum, o.mode,
                        (pool || cache) ? o.pool_blocks : 0, pool_metadata, 0, 0,
                        cache ? o.cache_bytes : 0, cache_effective, cache_metadata);
                }
                telemetry::csv_row(std::cout, o.run_id, "summary", status, o.pattern, o.seed, o.requests, o.keys,
                    o.bytes, o.interval_ms, o.sample_every, 0, 0, elapsed_ns, stats,
                    samples.capacity() * sizeof(telemetry::Sample), sequence_hash, result_checksum, o.mode,
                    (pool || cache) ? o.pool_blocks : 0, pool_metadata, cleanup_frees, post_cleanup_owned,
                    cache ? o.cache_bytes : 0, cache_effective, cache_metadata);
                std::cout.flush();
                if (!std::cout) { std::fprintf(stderr, "Cannot write metrics CSV.\n"); return 1; }
            }
        } catch (const std::bad_alloc&) { std::fprintf(stderr, "Cannot allocate statistics storage.\n"); return 1; }
    }
    if (o.trace && (std::fflush(stdout) != 0 || std::ferror(stdout))) {
        std::fprintf(stderr, "Cannot write request CSV.\n"); return 1;
    }
    return allocation_failed ? 1 : (stop_requested && completed != o.requests ? 130 : 0);
}
