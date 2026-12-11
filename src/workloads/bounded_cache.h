#ifndef QNX_BOUNDED_CACHE_H
#define QNX_BOUNDED_CACHE_H
#include "buffer_pool.h"

typedef struct {
    unsigned char *block;
    uint32_t key;
    uint64_t result;
    size_t previous, next;
} cache_entry_t;

/* One request thread owns the pool and the LRU list (head = newest).
 * Compute fills the block and must not keep its pointer. */
typedef struct {
    buffer_pool_t pool;
    cache_entry_t *entries;
    size_t block_bytes, entry_limit, head, tail;
    uint64_t peak_live, peak_owned;
} bounded_cache_t;
typedef uint64_t (*cache_compute_fn)(uint32_t key, unsigned char *block, size_t bytes);

static inline bool cache_init(bounded_cache_t *cache, size_t bytes, size_t blocks, size_t capacity,
                              void *(*allocate)(size_t), void (*deallocate)(void *)) {
    *cache = (bounded_cache_t){.block_bytes = bytes, .head = SIZE_MAX, .tail = SIZE_MAX};
    if (!pool_init(&cache->pool, bytes, blocks, allocate, deallocate)) return false;
    size_t limit = capacity / bytes;
    cache->entry_limit = limit < blocks ? limit : blocks;
    if (cache->entry_limit > SIZE_MAX / sizeof *cache->entries) return false;
    if (cache->entry_limit) cache->entries = calloc(cache->entry_limit, sizeof *cache->entries);
    return !cache->entry_limit || cache->entries;
}
static inline bool cache_valid(const bounded_cache_t *cache) {
    return pool_valid(&cache->pool) && (!cache->entry_limit || cache->entries);
}
static inline size_t cache_capacity(const bounded_cache_t *cache) { return cache->entry_limit * cache->block_bytes; }
static inline size_t cache_metadata(const bounded_cache_t *cache) { return cache->entries ? cache->entry_limit * sizeof *cache->entries : 0; }
static inline buffer_stats_t cache_stats(const bounded_cache_t *cache) { return cache->pool.stats; }

static inline void cache_unlink(bounded_cache_t *cache, size_t index) {
    cache_entry_t *entry = &cache->entries[index];
    if (entry->previous == SIZE_MAX) cache->head = entry->next;
    else cache->entries[entry->previous].next = entry->next;
    if (entry->next == SIZE_MAX) cache->tail = entry->previous;
    else cache->entries[entry->next].previous = entry->previous;
    entry->previous = entry->next = SIZE_MAX;
}
static inline void cache_front(bounded_cache_t *cache, size_t index) {
    cache_entry_t *entry = &cache->entries[index];
    entry->previous = SIZE_MAX;
    entry->next = cache->head;
    if (cache->head != SIZE_MAX) cache->entries[cache->head].previous = index;
    else cache->tail = index;
    cache->head = index;
}
static inline size_t cache_evict_lru(bounded_cache_t *cache) {
    size_t index = cache->tail;
    if (index == SIZE_MAX || !pool_release(&cache->pool, cache->entries[index].block)) return SIZE_MAX;
    cache_unlink(cache, index);
    cache->entries[index].block = NULL;
    --cache->pool.stats.cache_entries;
    cache->pool.stats.cache_bytes -= cache->block_bytes;
    ++cache->pool.stats.cache_evictions;
    return index;
}
static inline void cache_observe(bounded_cache_t *cache) {
    uint64_t live = cache->pool.stats.live_bytes, owned = live + cache->pool.stats.retained_bytes;
    if (live > cache->peak_live) cache->peak_live = live;
    if (owned > cache->peak_owned) cache->peak_owned = owned;
}

/* Resize between requests. Allocate metadata before changing state, so a
 * failed resize leaves the capacity, cached results and LRU order intact. */
static inline bool cache_set_capacity(bounded_cache_t *cache, size_t bytes) {
    if (!cache_valid(cache)) return false;
    size_t limit = bytes / cache->block_bytes;
    if (limit > cache->pool.blocks) limit = cache->pool.blocks;
    if (limit > SIZE_MAX / sizeof *cache->entries) return false;
    if (limit == cache->entry_limit) { pool_trim_idle(&cache->pool); return true; }
    cache_entry_t *replacement = limit ? calloc(limit, sizeof *replacement) : NULL;
    if (limit && !replacement) return false;
    size_t keep = cache->pool.stats.cache_entries;
    if (keep > limit) keep = limit;
    size_t old = cache->head;
    for (size_t i = 0; i < keep; ++i) {
        replacement[i] = cache->entries[old];
        old = cache->entries[old].next;
        replacement[i].previous = i ? i - 1 : SIZE_MAX;
        replacement[i].next = i + 1 < keep ? i + 1 : SIZE_MAX;
    }
    while (cache->pool.stats.cache_entries > keep) cache_evict_lru(cache);
    free(cache->entries);
    cache->entries = replacement;
    cache->entry_limit = limit;
    cache->head = keep ? 0 : SIZE_MAX;
    cache->tail = keep ? keep - 1 : SIZE_MAX;
    pool_trim_idle(&cache->pool);
    return true;
}

static inline bool cache_get(bounded_cache_t *cache, uint32_t key, uint64_t *result, cache_compute_fn compute) {
    cache->peak_live = cache->peak_owned = 0;
    cache_observe(cache);
    if (!cache_valid(cache)) return false;
    buffer_stats_t *stats = &cache->pool.stats;
    for (size_t i = 0; i < cache->entry_limit; ++i) {
        cache_entry_t *entry = &cache->entries[i];
        if (entry->block && entry->key == key) {
            ++stats->cache_hits;
            *result = entry->result;
            cache_unlink(cache, i);
            cache_front(cache, i);
            return true;
        }
    }
    ++stats->cache_misses;
    if (!cache->entry_limit) {
        ++stats->cache_bypasses;
        unsigned char *block = pool_acquire(&cache->pool);
        cache_observe(cache);
        if (!block) return false;
        *result = compute(key, block, cache->block_bytes);
        return pool_release(&cache->pool, block);
    }
    size_t index = 0;
    if (stats->cache_entries == cache->entry_limit) {
        /* Evict before acquiring: no extra scratch block above the budget. */
        index = cache_evict_lru(cache);
        if (index == SIZE_MAX) return false;
    } else {
        while (cache->entries[index].block) ++index;
    }
    uint64_t failures_before = stats->allocation_failures;
    unsigned char *block = pool_acquire(&cache->pool);
    if (!block && stats->cache_entries && stats->allocation_failures > failures_before) {
        /* Kernel denied growth: reuse the LRU payload, retaining the denial
         * counter and recording successful recovery separately. */
        index = cache_evict_lru(cache);
        if (index == SIZE_MAX) return false;
        block = pool_acquire(&cache->pool);
        if (block) ++stats->recovered_allocations;
    }
    cache_observe(cache);
    if (!block) return false;
    *result = compute(key, block, cache->block_bytes);
    cache_entry_t *entry = &cache->entries[index];
    entry->block = block;
    entry->key = key;
    entry->result = *result;
    cache_front(cache, index);
    ++stats->cache_entries;
    stats->cache_bytes += cache->block_bytes;
    return true;
}

static inline void cache_clear(bounded_cache_t *cache) {
    if (cache->entries) {
        for (size_t i = 0; i < cache->entry_limit; ++i) {
            if (cache->entries[i].block) pool_release(&cache->pool, cache->entries[i].block);
            cache->entries[i] = (cache_entry_t){0};
        }
    }
    cache->head = cache->tail = SIZE_MAX;
    cache->pool.stats.cache_entries = cache->pool.stats.cache_bytes = 0;
    pool_clear(&cache->pool);
}
static inline void cache_destroy(bounded_cache_t *cache) {
    cache_clear(cache);
    free(cache->entries);
    cache->entries = NULL;
    cache->entry_limit = 0;
    pool_destroy(&cache->pool);
}
#endif
