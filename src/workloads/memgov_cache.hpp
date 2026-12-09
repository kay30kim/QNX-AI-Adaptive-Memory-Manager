#ifndef QNX_MEMGOV_CACHE_HPP
#define QNX_MEMGOV_CACHE_HPP
#include "bounded_cache.hpp"
#include <chrono>
#include <cstdio>
#ifdef __QNXNTO__
#include <sys/mman.h>
#include "../libmemgov/libmemgov.h"

namespace runtime {
// Opt-in allocator: unmapping actually returns private pages to QNX. Payload
// accounting excludes the size header/page rounding; policy accounting includes it.
inline void* cache_map(size_t bytes) {
    if (bytes > SIZE_MAX - sizeof(size_t)) return nullptr;
    void* p = mmap(nullptr, bytes + sizeof(size_t), PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) return nullptr;
    *static_cast<size_t*>(p) = bytes + sizeof(size_t);
    return static_cast<size_t*>(p) + 1;
}
inline void cache_unmap(void* p) {
    if (!p) return;
    size_t* base = static_cast<size_t*>(p) - 1;
    munmap(base, *base);
}

// Owned and polled by the cache's request thread, only between computations.
// This is a budget/reclaim client, not a solver or an AI policy provider.
class MemgovCache {
    memgov_client_t client_{};
    size_t wanted_, block_, ceiling_;
    uint64_t last_limit_ = UINT64_MAX;
    uint64_t last_reclaimable_ = UINT64_MAX;
    bool connected_ = false;
    std::chrono::steady_clock::time_point next_{};
    unsigned updates_ = 0, reclaims_ = 0, disconnects_ = 0, reclaim_reports_ = 0;
    uint64_t released_ = 0;
    static void timeout() {
        uint64_t ns = 100000000;
        TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, nullptr, &ns, nullptr);
    }
    void log(const char* event, const BoundedCache& cache, uint64_t released = 0) const {
        std::fprintf(stderr, "memgov_cache event=%s connected=%d limit_bytes=%llu capacity_bytes=%zu released_bytes=%llu\n",
                     event, connected_, static_cast<unsigned long long>(last_limit_ == UINT64_MAX ? 0 : last_limit_),
                     cache.effective_capacity_bytes(), static_cast<unsigned long long>(released));
    }
    void fallback(BoundedCache& cache, const char* stage, int error) {
        // Keep the failing operation/error before disconnect/cleanup changes errno.
        // This distinguishes IPC timeouts from a missing governor or cache error.
        std::fprintf(stderr, "memgov_cache failure_stage=%s error=%d rpc_timeout_ms=100\n", stage, error);
        if (connected_) { ++disconnects_; memgov_disconnect(&client_); }
        connected_ = false;
        cache.set_capacity(0);
        log("fallback", cache);
    }
public:
    MemgovCache(BoundedCache& cache, size_t wanted, size_t block, const char* name = "memory_workload")
        : wanted_(wanted), block_(block), ceiling_(wanted) {
        client_.fd = client_.chid = client_.coid = -1;
        connected_ = memgov_connect(&client_, name) == 0;
        if (!connected_) fallback(cache, "connect", errno);
        else poll(cache, true);
    }
    ~MemgovCache() { memgov_disconnect(&client_); }
    MemgovCache(const MemgovCache&) = delete;
    MemgovCache& operator=(const MemgovCache&) = delete;
    void poll(BoundedCache& cache, bool force = false) {
        if (!connected_) return; // Explicit restart reconnects; never silently regain a large cache.
        auto now = std::chrono::steady_clock::now();
        if (!force && now < next_) return;
        next_ = now + std::chrono::milliseconds(100);
        memgov_policy_t policy{};
        timeout();
        const int policy_error = devctl(client_.fd, DCMD_MEMGOV_POLICY, &policy, sizeof policy, nullptr);
        if (policy_error != EOK) {
            fallback(cache, "policy", policy_error); return;
        }
        const uint64_t limit = policy.enforced ? (policy.cap_bytes ? policy.cap_bytes : policy.budget_bytes) : 0;
        if (limit != last_limit_) ceiling_ = wanted_;
        const size_t page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
        const uint64_t mapped_block = ((block_ + sizeof(size_t) + page - 1) / page) * page;
        const auto stats = cache.stats();
        const uint64_t mapped = (stats.live_bytes + stats.retained_bytes) / block_ * mapped_block;
        const uint64_t other = policy.private_bytes > mapped ? policy.private_bytes - mapped : 0;
        // Leave one scratch block plus 1 MiB for runtime/reporting overhead.
        const uint64_t reserve = other + mapped_block + 1048576;
        const uint64_t allowed = !limit ? wanted_ : limit > reserve ? ((limit - reserve) / mapped_block) * block_ : 0;
        const size_t target = static_cast<size_t>(std::min<uint64_t>(ceiling_, allowed));
        const bool changed = limit != last_limit_ || target != cache.effective_capacity_bytes();
        last_limit_ = limit;
        if (!cache.set_capacity(target)) { fallback(cache, "cache_capacity", 0); return; }
        if (changed) { ++updates_; log("policy", cache); }
        // Query the pending request as well as draining pulses: no missed pulse
        // can leave a reclaim outstanding. No payload is in use at this point.
        for (unsigned i = 0; i < 8 && memgov_wait(&client_, 0) != -1; ++i) {}
        memgov_reclaim_t request{};
        timeout();
        if (memgov_reclaim_info(&client_, &request) != 0) { fallback(cache, "reclaim_info", errno); return; }
        if (request.id) {
            const uint64_t before = cache.stats().live_bytes + cache.stats().retained_bytes;
            // Release all cached results, retaining the immutable request stream.
            const bool ok = cache.set_capacity(0);
            const uint64_t after = cache.stats().live_bytes + cache.stats().retained_bytes;
            const uint64_t released = before > after ? before - after : 0;
            if (ok) ceiling_ = 0; // Don't refill the just-reclaimed cache at the next poll.
            timeout();
            if (memgov_reclaim_ack(&client_, request.id, released, !released) != 0) { fallback(cache, "reclaim_ack", errno); return; }
            last_reclaimable_ = UINT64_MAX; // Reconcile after the server credits this acknowledgement.
            ++reclaims_; released_ += released;
            log("reclaim", cache, released);
        }
        // This is persistent state in memgov, not a heartbeat. Repeating an
        // unchanged value every 100 ms floods the shared stream with N clients.
        // Health reports keep their own cadence; every reclaimable change and
        // the post-acknowledgement value still reaches the governor.
        const uint64_t reclaimable = cache.stats().cache_bytes;
        if (reclaimable != last_reclaimable_) {
            timeout();
            if (memgov_set_reclaimable(&client_, reclaimable) != 0) { fallback(cache, "set_reclaimable", errno); return; }
            last_reclaimable_ = reclaimable;
            ++reclaim_reports_;
        }
    }
    void summary() const {
        std::fprintf(stderr, "memgov_cache updates=%u reclaims=%u disconnects=%u released_bytes=%llu connected=%d reclaim_reports=%u\n",
                     updates_, reclaims_, disconnects_, static_cast<unsigned long long>(released_), connected_, reclaim_reports_);
    }
    bool connected() const { return connected_; }
    void health(uint64_t requests, uint64_t failures, uint64_t p99_us, uint64_t rps_milli, uint64_t capacity) {
        if (!connected_) return;
        const char* keys[] = {"health", "requests", "failures", "p99_us", "rps_milli", "cache_capacity"};
        int64_t vals[] = {1, static_cast<int64_t>(requests), static_cast<int64_t>(failures),
                          static_cast<int64_t>(p99_us), static_cast<int64_t>(rps_milli), static_cast<int64_t>(capacity)};
        timeout();
        memgov_report(&client_, 0, 6, keys, vals);
    }
    uint64_t released_bytes() const { return released_; }
};
}
#endif
#endif
