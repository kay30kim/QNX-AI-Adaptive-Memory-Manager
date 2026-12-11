#include "../src/workloads/bounded_cache.h"
#include "test_allocator.h"
#include <string.h>

static unsigned computations;
static uint64_t compute(uint32_t key, unsigned char* block, size_t bytes) {
    ++computations;
    uint64_t result = 0;
    for (size_t i = 0; i < bytes; ++i) { block[i] = (key + i) & 255; result += block[i]; }
    return result;
}
int main(void) {
    uint64_t a = 0, result = 0;
    bounded_cache_t invalid;
    CHECK(!cache_init(&invalid, 0, 2, 64, malloc, free));
    CHECK(!cache_valid(&invalid) && !cache_get(&invalid, 1, &result, compute));
    CHECK(!cache_set_capacity(&invalid, 64));
    {
        bounded_cache_t cache;
        CHECK(cache_init(&cache, 32, 8, 65, allocate, deallocate));
        CHECK(cache_valid(&cache) && cache_capacity(&cache) == 64);
        CHECK(cache_get(&cache, 1, &a, compute));
        CHECK(cache_get(&cache, 2, &result, compute));
        CHECK(cache_get(&cache, 1, &result, compute) && result == a);
        CHECK(computations == 2); // a hit must not invoke computation
        CHECK(cache_get(&cache, 3, &result, compute)); // evicts key 2, not key 1
        CHECK(cache_get(&cache, 1, &result, compute) && result == a);
        CHECK(computations == 3);
        CHECK(cache_get(&cache, 2, &result, compute)); // miss, evicts key 3
        const buffer_stats_t s = cache_stats(&cache);
        CHECK(s.cache_hits == 2 && s.cache_misses == 4 && s.cache_evictions == 2);
        CHECK(s.allocations == 2 && s.pool_hits == 2 && s.invalid_releases == 0);
        CHECK(s.cache_bytes == 64 && s.live_bytes == 64 && s.retained_bytes == 0);
        CHECK(outstanding_count == 2);
        cache_clear(&cache);
        CHECK(outstanding_count == 0 && cache_stats(&cache).frees == 2 && cache_stats(&cache).cache_entries == 0);
        cache_clear(&cache);
        CHECK(cache_stats(&cache).frees == 2);
        CHECK(cache_get(&cache, 1, &result, compute) && result == a);
        cache_destroy(&cache);
    }
    CHECK(outstanding_count == 0);
    {
        bounded_cache_t cache;
        CHECK(cache_init(&cache, 32, 1, 1024, allocate, deallocate));
        CHECK(cache_capacity(&cache) == 32);
        for (uint32_t key = 0; key < 100; ++key) {
            CHECK(cache_get(&cache, key, &result, compute));
            CHECK(cache_stats(&cache).cache_bytes <= 32 && outstanding_count == 1);
        }
        CHECK(cache_stats(&cache).cache_evictions == 99 && cache_stats(&cache).pool_exhaustions == 0);
        CHECK(cache_stats(&cache).allocations == 1 && cache_stats(&cache).pool_hits == 99);
        cache_destroy(&cache);
    }
    CHECK(outstanding_count == 0);
    for (unsigned trial = 0; trial < 2; ++trial) {
        size_t limit = trial ? 31 : 0;
        bounded_cache_t cache;
        CHECK(cache_init(&cache, 32, 1, limit, allocate, deallocate));
        CHECK(cache_valid(&cache) && cache_capacity(&cache) == 0);
        CHECK(cache_get(&cache, 1, &result, compute) && result == a);
        CHECK(cache_get(&cache, 1, &result, compute) && result == a);
        CHECK(cache_stats(&cache).cache_bypasses == 2 && cache_stats(&cache).cache_hits == 0);
        CHECK(cache_stats(&cache).cache_bytes == 0 && cache_stats(&cache).retained_bytes == 32);
        cache_destroy(&cache);
    }
    CHECK(outstanding_count == 0);
    {
        bounded_cache_t cache;
        CHECK(cache_init(&cache, 32, 2, 64, allocate, deallocate));
        CHECK(cache_get(&cache, 1, &result, compute));
        fail_next = true;
        CHECK(cache_get(&cache, 2, &result, compute));
        CHECK(cache_stats(&cache).allocation_failures == 1 && cache_stats(&cache).cache_entries == 1);
        CHECK(cache_stats(&cache).recovered_allocations == 1 && cache_stats(&cache).cache_evictions == 1);
        CHECK(cache_stats(&cache).allocations == 1 && outstanding_count == 1);
        const unsigned before = computations;
        CHECK(cache_get(&cache, 2, &result, compute));
        CHECK(computations == before); // recovered result is cached correctly
        CHECK(cache_get(&cache, 1, &result, compute) && result == a);
        CHECK(cache_get(&cache, 2, &result, compute));
        CHECK(cache_stats(&cache).cache_entries == 2 && cache_stats(&cache).invalid_releases == 0);
        cache_destroy(&cache);
    }
    CHECK(outstanding_count == 0);
    {
        // Under sustained allocation denial, existing payloads still serve new
        // work. Verify LRU selection, exact results, ownership and raw counters.
        bounded_cache_t cache;
        CHECK(cache_init(&cache, 32, 8, 256, allocate, deallocate));
        for (uint32_t key = 1; key <= 3; ++key) CHECK(cache_get(&cache, key, &result, compute));
        CHECK(cache_get(&cache, 1, &a, compute)); // LRU is key 2
        deny_growth = true;
        CHECK(cache_get(&cache, 4, &result, compute));
        unsigned before = computations;
        CHECK(cache_get(&cache, 1, &result, compute) && result == a);
        CHECK(cache_get(&cache, 3, &result, compute));
        CHECK(computations == before); // eviction kept both newer entries
        for (uint32_t key = 5; key < 205; ++key) {
            CHECK(cache_get(&cache, key, &result, compute));
            uint64_t expected = 0;
            for (size_t i = 0; i < 32; ++i) expected += (key + i) & 255;
            CHECK(result == expected);
            CHECK(outstanding_count == 3 && cache_stats(&cache).live_bytes == 96);
            CHECK(cache_stats(&cache).retained_bytes == 0 && cache_stats(&cache).cache_entries == 3);
        }
        const buffer_stats_t s = cache_stats(&cache);
        CHECK(s.allocation_failures == 201 && s.recovered_allocations == 201);
        CHECK(s.allocations == 3 && s.cache_evictions == 201 && s.invalid_releases == 0);
        CHECK(s.pool_exhaustions == 0 && cache.peak_owned == 96);
        deny_growth = false;
        CHECK(cache_get(&cache, 205, &result, compute)); // growth may resume
        CHECK(cache_stats(&cache).cache_entries == 4 && outstanding_count == 4);
        cache_clear(&cache);
        CHECK(outstanding_count == 0 && cache_stats(&cache).allocations == cache_stats(&cache).frees);
        cache_destroy(&cache);
    }
    CHECK(outstanding_count == 0);
    for (unsigned trial = 0; trial < 2; ++trial) {
        size_t limit = trial ? 64 : 0;
        // No block exists to recycle: a failed cold/bypass request remains a
        // real failure, leaves its output untouched and does not compute.
        bounded_cache_t cache;
        CHECK(cache_init(&cache, 32, 2, limit, allocate, deallocate));
        result = UINT64_MAX;
        const unsigned before = computations;
        fail_next = true;
        CHECK(!cache_get(&cache, 1, &result, compute));
        CHECK(result == UINT64_MAX && computations == before && outstanding_count == 0);
        CHECK(cache_stats(&cache).allocation_failures == 1 && cache_stats(&cache).recovered_allocations == 0);
        CHECK(cache_get(&cache, 1, &result, compute) && result == a);
        cache_destroy(&cache);
    }
    CHECK(outstanding_count == 0);
    {
        bounded_cache_t cache;
        CHECK(cache_init(&cache, 32, 4, 0, allocate, deallocate));
        CHECK(cache_set_capacity(&cache, 128));
        for (uint32_t key = 1; key <= 4; ++key) CHECK(cache_get(&cache, key, &result, compute));
        CHECK(cache_get(&cache, 1, &a, compute)); // MRU order: 1,4,3,2
        CHECK(cache_set_capacity(&cache, 65));
        CHECK(cache_capacity(&cache) == 64 && outstanding_count == 2);
        CHECK(cache_stats(&cache).cache_evictions == 2 && cache_stats(&cache).frees == 2);
        CHECK(cache_stats(&cache).live_bytes == 64 && cache_stats(&cache).retained_bytes == 0);
        const unsigned before = computations;
        CHECK(cache_get(&cache, 4, &result, compute));
        CHECK(cache_get(&cache, 1, &result, compute) && result == a);
        CHECK(computations == before); // survivors retain results
        CHECK(cache_set_capacity(&cache, SIZE_MAX)); // capped by original pool limit
        CHECK(cache_capacity(&cache) == 128 && outstanding_count == 2);
        fail_next = true;
        CHECK(cache_get(&cache, 5, &result, compute));
        CHECK(cache_stats(&cache).allocation_failures == 1 && cache_stats(&cache).recovered_allocations == 1);
        CHECK(cache_get(&cache, 1, &result, compute) && result == a);
        CHECK(cache_set_capacity(&cache, 0) && outstanding_count == 0);
        CHECK(cache_stats(&cache).cache_entries == 0 && cache_metadata(&cache) == 0);
        CHECK(cache_get(&cache, 1, &result, compute) && result == a);
        CHECK(cache_set_capacity(&cache, 0) && outstanding_count == 0); // trims bypass scratch too
        CHECK(cache_set_capacity(&cache, 32));
        CHECK(cache_get(&cache, 1, &result, compute) && result == a);
        cache_destroy(&cache);
    }
    CHECK(outstanding_count == 0);
    {
        // Independent LRU reference across repeated resize/request cycles.
        bounded_cache_t cache;
        CHECK(cache_init(&cache, 32, 8, 0, allocate, deallocate));
        uint32_t lru[8]; // oldest first
        size_t count = 0;
        size_t capacity = 0;
        uint64_t hits = 0, misses = 0, evictions = 0;
        for (uint32_t step = 0; step < 500; ++step) {
            if (step % 7 == 0) {
                const size_t bytes = ((step * 13) % 11) * 32 + 7;
                capacity = bytes / 32 < 8 ? bytes / 32 : 8;
                while (count > capacity) { memmove(lru, lru + 1, --count * sizeof *lru); ++evictions; }
                CHECK(cache_set_capacity(&cache, bytes));
                CHECK(outstanding_count == count);
                CHECK(cache_stats(&cache).retained_bytes == 0);
            }
            const uint32_t key = (step * 17 + step / 3) % 13;
            size_t found = 0;
            while (found < count && lru[found] != key) ++found;
            if (found < count) {
                ++hits;
                memmove(lru + found, lru + found + 1, (count - found - 1) * sizeof *lru);
                lru[count - 1] = key;
            } else {
                ++misses;
                if (capacity) {
                    if (count == capacity) { memmove(lru, lru + 1, --count * sizeof *lru); ++evictions; }
                    lru[count++] = key;
                }
            }
            CHECK(cache_get(&cache, key, &result, compute));
            uint64_t expected = 0;
            for (size_t i = 0; i < 32; ++i) expected += (key + i) & 255;
            CHECK(result == expected);
            const buffer_stats_t s = cache_stats(&cache);
            CHECK(s.cache_hits == hits && s.cache_misses == misses && s.cache_evictions == evictions);
            CHECK(s.cache_entries == count && s.cache_bytes == count * 32);
            CHECK(s.allocations - s.frees == outstanding_count && s.invalid_releases == 0);
        }
        cache_clear(&cache);
        CHECK(outstanding_count == 0 && cache_stats(&cache).allocations == cache_stats(&cache).frees);
        cache_destroy(&cache);
    }
    CHECK(outstanding_count == 0);
    cache_destroy(&invalid);
    puts("BOUNDED_CACHE_UNIT_PASS");
}
