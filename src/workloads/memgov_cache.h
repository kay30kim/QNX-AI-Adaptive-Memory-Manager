#ifndef QNX_MEMGOV_CACHE_H
#define QNX_MEMGOV_CACHE_H
#include "bounded_cache.h"
#ifdef __QNXNTO__
#include <inttypes.h>
#include <stdio.h>
#include <time.h>
#include <sys/mman.h>
#include "../libmemgov/libmemgov.h"

/* Unmapping returns private pages to QNX. Payload counters exclude the length
 * header and page rounding; policy accounting includes both. */
static inline void *cache_map(size_t bytes) {
    if (bytes > SIZE_MAX - sizeof(size_t)) return NULL;
    size_t *base = mmap(NULL, bytes + sizeof(size_t), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (base == MAP_FAILED) return NULL;
    *base = bytes + sizeof(size_t);
    return base + 1;
}
static inline void cache_unmap(void *p) {
    if (!p) return;
    size_t *base = (size_t *)p - 1;
    munmap(base, *base);
}

/* The request thread polls this budget/reclaim client between computations. */
typedef struct {
    memgov_client_t client;
    size_t wanted, block, ceiling;
    uint64_t last_limit, last_reclaimable, next_poll_ns;
    bool connected;
    unsigned updates, reclaims, disconnects, reclaim_reports;
    uint64_t released_bytes;
} memgov_cache_t;

static inline void memgov_cache_timeout(void) {
    uint64_t ns = 100000000;
    TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, NULL, &ns, NULL);
}
static inline void memgov_cache_log(const memgov_cache_t *gov, const char *event,
                                    const bounded_cache_t *cache, uint64_t released) {
    fprintf(stderr, "memgov_cache event=%s connected=%d limit_bytes=%" PRIu64 " capacity_bytes=%zu released_bytes=%" PRIu64 "\n",
            event, gov->connected, gov->last_limit == UINT64_MAX ? 0 : gov->last_limit, cache_capacity(cache), released);
}
static inline void memgov_cache_fallback(memgov_cache_t *gov, bounded_cache_t *cache, const char *stage, int error) {
    /* Preserve the failing operation/error before cleanup changes errno. */
    fprintf(stderr, "memgov_cache failure_stage=%s error=%d rpc_timeout_ms=100\n", stage, error);
    if (gov->connected) { ++gov->disconnects; memgov_disconnect(&gov->client); }
    gov->connected = false;
    cache_set_capacity(cache, 0);
    memgov_cache_log(gov, "fallback", cache, 0);
}
static inline void memgov_cache_poll(memgov_cache_t *gov, bounded_cache_t *cache, bool force) {
    if (!gov->connected) return; /* Explicit restart reconnects. */
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    uint64_t now_ns = (uint64_t)now.tv_sec * 1000000000 + now.tv_nsec;
    if (!force && now_ns < gov->next_poll_ns) return;
    gov->next_poll_ns = now_ns + 100000000;
    memgov_policy_t policy = {0};
    memgov_cache_timeout();
    int error = devctl(gov->client.fd, DCMD_MEMGOV_POLICY, &policy, sizeof policy, NULL);
    if (error != EOK) { memgov_cache_fallback(gov, cache, "policy", error); return; }
    uint64_t limit = policy.enforced ? (policy.cap_bytes ? policy.cap_bytes : policy.budget_bytes) : 0;
    if (limit != gov->last_limit) gov->ceiling = gov->wanted;
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    uint64_t mapped_block = ((gov->block + sizeof(size_t) + page - 1) / page) * page;
    buffer_stats_t stats = cache_stats(cache);
    uint64_t mapped = (stats.live_bytes + stats.retained_bytes) / gov->block * mapped_block;
    uint64_t other = policy.private_bytes > mapped ? policy.private_bytes - mapped : 0;
    /* Reserve one scratch block plus 1 MiB for runtime/reporting overhead. */
    uint64_t reserve = other + mapped_block + 1048576;
    uint64_t allowed = !limit ? gov->wanted : limit > reserve ? ((limit - reserve) / mapped_block) * gov->block : 0;
    size_t target = gov->ceiling < allowed ? gov->ceiling : (size_t)allowed;
    bool changed = limit != gov->last_limit || target != cache_capacity(cache);
    gov->last_limit = limit;
    if (!cache_set_capacity(cache, target)) { memgov_cache_fallback(gov, cache, "cache_capacity", 0); return; }
    if (changed) { ++gov->updates; memgov_cache_log(gov, "policy", cache, 0); }
    /* Query pending requests too: a missed pulse must not lose a reclaim. */
    for (unsigned i = 0; i < 8 && memgov_wait(&gov->client, 0) != -1; ++i) {}
    memgov_reclaim_t request = {0};
    memgov_cache_timeout();
    if (memgov_reclaim_info(&gov->client, &request) != 0) { memgov_cache_fallback(gov, cache, "reclaim_info", errno); return; }
    if (request.id) {
        stats = cache_stats(cache);
        uint64_t before = stats.live_bytes + stats.retained_bytes;
        bool ok = cache_set_capacity(cache, 0);
        stats = cache_stats(cache);
        uint64_t after = stats.live_bytes + stats.retained_bytes;
        uint64_t released = before > after ? before - after : 0;
        if (ok) gov->ceiling = 0; /* Don't immediately refill reclaimed memory. */
        memgov_cache_timeout();
        if (memgov_reclaim_ack(&gov->client, request.id, released, !released) != 0) {
            memgov_cache_fallback(gov, cache, "reclaim_ack", errno); return;
        }
        gov->last_reclaimable = UINT64_MAX;
        ++gov->reclaims;
        gov->released_bytes += released;
        memgov_cache_log(gov, "reclaim", cache, released);
    }
    /* Report persistent state only when changed or after an acknowledgement. */
    uint64_t reclaimable = cache_stats(cache).cache_bytes;
    if (reclaimable != gov->last_reclaimable) {
        memgov_cache_timeout();
        if (memgov_set_reclaimable(&gov->client, reclaimable) != 0) {
            memgov_cache_fallback(gov, cache, "set_reclaimable", errno); return;
        }
        gov->last_reclaimable = reclaimable;
        ++gov->reclaim_reports;
    }
}
static inline void memgov_cache_init(memgov_cache_t *gov, bounded_cache_t *cache, const char *name) {
    *gov = (memgov_cache_t){.wanted = cache_capacity(cache), .block = cache->block_bytes,
                           .ceiling = cache_capacity(cache), .last_limit = UINT64_MAX, .last_reclaimable = UINT64_MAX};
    gov->client.fd = gov->client.chid = gov->client.coid = -1;
    gov->connected = memgov_connect(&gov->client, name) == 0;
    if (!gov->connected) memgov_cache_fallback(gov, cache, "connect", errno);
    else memgov_cache_poll(gov, cache, true);
}
static inline void memgov_cache_destroy(memgov_cache_t *gov) { memgov_disconnect(&gov->client); }
static inline void memgov_cache_summary(const memgov_cache_t *gov) {
    fprintf(stderr, "memgov_cache updates=%u reclaims=%u disconnects=%u released_bytes=%" PRIu64 " connected=%d reclaim_reports=%u\n",
            gov->updates, gov->reclaims, gov->disconnects, gov->released_bytes, gov->connected, gov->reclaim_reports);
}
static inline void memgov_cache_health(memgov_cache_t *gov, uint64_t requests, uint64_t failures,
                                      uint64_t p99_us, uint64_t rps_milli, uint64_t capacity) {
    if (!gov->connected) return;
    const char *keys[] = {"health", "requests", "failures", "p99_us", "rps_milli", "cache_capacity"};
    int64_t values[] = {1, (int64_t)requests, (int64_t)failures, (int64_t)p99_us, (int64_t)rps_milli, (int64_t)capacity};
    memgov_cache_timeout();
    memgov_report(&gov->client, 0, 6, keys, values);
}
#endif
#endif
