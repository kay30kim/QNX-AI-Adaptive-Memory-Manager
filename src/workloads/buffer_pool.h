#ifndef QNX_BUFFER_POOL_H
#define QNX_BUFFER_POOL_H
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

typedef struct {
    uint64_t allocation_calls, allocations, frees, allocation_failures;
    uint64_t recovered_allocations;
    uint64_t pool_hits, pool_misses, pool_exhaustions, invalid_releases;
    uint64_t allocated_bytes, live_bytes, retained_bytes;
    uint64_t cache_hits, cache_misses, cache_evictions, cache_bypasses;
    uint64_t cache_bytes, cache_entries;
} buffer_stats_t;

typedef struct { unsigned char *data; bool used; } buffer_slot_t;
typedef struct {
    size_t block_bytes, blocks;
    buffer_slot_t *slots;
    buffer_stats_t stats;
    void *(*allocate)(size_t);
    void (*deallocate)(void *);
} buffer_pool_t;

/* Single owner, fixed capacity, lazy payload allocation. No heap fallback.
 * Initialize once, return borrowed pointers once, then destroy the pool. */
static inline bool pool_init(buffer_pool_t *pool, size_t bytes, size_t blocks,
                             void *(*allocate)(size_t), void (*deallocate)(void *)) {
    *pool = (buffer_pool_t){.block_bytes = bytes, .allocate = allocate, .deallocate = deallocate};
    if (!bytes || !blocks || !allocate || !deallocate ||
        blocks > SIZE_MAX / bytes || blocks > SIZE_MAX / sizeof(buffer_slot_t)) return false;
    pool->slots = calloc(blocks, sizeof *pool->slots);
    if (!pool->slots) return false;
    pool->blocks = blocks;
    return true;
}

static inline bool pool_valid(const buffer_pool_t *pool) { return pool->blocks != 0; }
static inline size_t pool_capacity(const buffer_pool_t *pool) { return pool->blocks * pool->block_bytes; }
static inline size_t pool_metadata(const buffer_pool_t *pool) { return pool->blocks * sizeof *pool->slots; }

static inline unsigned char *pool_acquire(buffer_pool_t *pool) {
    buffer_stats_t *stats = &pool->stats;
    for (size_t i = 0; i < pool->blocks; ++i) {
        buffer_slot_t *slot = &pool->slots[i];
        if (slot->data && !slot->used) {
            slot->used = true;
            ++stats->pool_hits;
            stats->live_bytes += pool->block_bytes;
            stats->retained_bytes -= pool->block_bytes;
            return slot->data;
        }
    }
    ++stats->pool_misses;
    for (size_t i = 0; i < pool->blocks; ++i) {
        buffer_slot_t *slot = &pool->slots[i];
        if (!slot->data) {
            ++stats->allocation_calls;
            slot->data = pool->allocate(pool->block_bytes);
            if (!slot->data) { ++stats->allocation_failures; return NULL; }
            slot->used = true;
            ++stats->allocations;
            stats->allocated_bytes += pool->block_bytes;
            stats->live_bytes += pool->block_bytes;
            return slot->data;
        }
    }
    ++stats->pool_exhaustions;
    return NULL;
}

static inline bool pool_release(buffer_pool_t *pool, unsigned char *block) {
    for (size_t i = 0; i < pool->blocks; ++i) {
        buffer_slot_t *slot = &pool->slots[i];
        if (block && slot->data == block && slot->used) {
            slot->used = false;
            pool->stats.live_bytes -= pool->block_bytes;
            pool->stats.retained_bytes += pool->block_bytes;
            return true;
        }
    }
    ++pool->stats.invalid_releases;
    return false;
}

/* Checked-out pointers remain valid; only idle payloads are freed. */
static inline size_t pool_trim_idle(buffer_pool_t *pool) {
    size_t freed = 0;
    for (size_t i = 0; i < pool->blocks; ++i) {
        buffer_slot_t *slot = &pool->slots[i];
        if (slot->data && !slot->used) {
            pool->deallocate(slot->data);
            slot->data = NULL;
            ++pool->stats.frees;
            pool->stats.retained_bytes -= pool->block_bytes;
            freed += pool->block_bytes;
        }
    }
    return freed;
}

/* Clear is reusable. Destroy also frees metadata. Both are idempotent.
 * Call only after clients have stopped using all borrowed pointers. */
static inline void pool_clear(buffer_pool_t *pool) {
    for (size_t i = 0; i < pool->blocks; ++i) {
        buffer_slot_t *slot = &pool->slots[i];
        if (slot->data) { pool->deallocate(slot->data); ++pool->stats.frees; }
        *slot = (buffer_slot_t){0};
    }
    pool->stats.live_bytes = pool->stats.retained_bytes = 0;
}
static inline void pool_destroy(buffer_pool_t *pool) {
    pool_clear(pool);
    free(pool->slots);
    pool->slots = NULL;
    pool->blocks = 0;
}
#endif
