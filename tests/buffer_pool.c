#include "../src/workloads/buffer_pool.h"
#include "test_allocator.h"

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    buffer_pool_t zero_bytes, zero_blocks, overflow;
    CHECK(!pool_init(&zero_bytes, 0, 2, malloc, free));
    CHECK(!pool_init(&zero_blocks, 8, 0, malloc, free));
    CHECK(!pool_init(&overflow, SIZE_MAX, 2, malloc, free));
    CHECK(!pool_valid(&zero_bytes) && !pool_valid(&zero_blocks) && !pool_valid(&overflow));
    CHECK(!pool_acquire(&zero_bytes) && !pool_acquire(&zero_blocks) && !pool_acquire(&overflow));
    {
        buffer_pool_t pool;
        CHECK(pool_init(&pool, 32, 2, allocate, deallocate));
        unsigned char *a = pool_acquire(&pool);
        unsigned char *b = pool_acquire(&pool);
        CHECK(a && b && a != b && pool_capacity(&pool) == 64);
        CHECK(pool.stats.live_bytes == 64 && outstanding_count == 2);
        CHECK(!pool_acquire(&pool));
        CHECK(pool.stats.pool_exhaustions == 1 && pool.stats.allocation_calls == 2);
        a[0] = 123;
        CHECK(pool_release(&pool, a));
        CHECK(!pool_release(&pool, a));
        unsigned char foreign = 0;
        CHECK(!pool_release(&pool, &foreign) && !pool_release(&pool, NULL));
        buffer_pool_t other;
        CHECK(pool_init(&other, 32, 1, allocate, deallocate));
        CHECK(!pool_release(&other, b));
        CHECK(pool.stats.live_bytes == 32 && pool.stats.retained_bytes == 32);
        unsigned char *reused = pool_acquire(&pool);
        CHECK(reused == a && reused[0] == 123);
        CHECK(pool.stats.pool_hits == 1 && pool.stats.allocations == 2);
        CHECK(pool_release(&pool, reused) && pool_release(&pool, b));
        for (int i = 0; i < 1000; ++i) {
            unsigned char *p = pool_acquire(&pool);
            CHECK(p && pool_release(&pool, p));
            CHECK(pool.stats.live_bytes + pool.stats.retained_bytes <= pool_capacity(&pool));
        }
        CHECK(pool.stats.allocations == 2 && pool.stats.pool_hits == 1001);
        pool_clear(&pool);
        CHECK(pool.stats.frees == 2 && pool.stats.retained_bytes == 0 && outstanding_count == 0);
        pool_clear(&pool);
        CHECK(pool.stats.frees == 2);
        // Reuse after clear and destruction with an outstanding lease must not leak.
        CHECK(pool_acquire(&pool));
        pool_destroy(&other);
        pool_destroy(&pool);
    }
    CHECK(outstanding_count == 0);
    {
        buffer_pool_t pool;
        CHECK(pool_init(&pool, 16, 1, allocate, deallocate));
        fail_next = true;
        CHECK(!pool_acquire(&pool));
        CHECK(pool.stats.allocation_failures == 1 && pool.stats.pool_exhaustions == 0);
        CHECK(pool.stats.live_bytes == 0 && pool.stats.retained_bytes == 0);
        unsigned char *p = pool_acquire(&pool);
        CHECK(p && pool_release(&pool, p));
        CHECK(pool.stats.allocation_calls == 2 && pool.stats.allocations == 1);
        pool_destroy(&pool);
    }
    CHECK(outstanding_count == 0);
    {
        buffer_pool_t pool;
        CHECK(pool_init(&pool, 32, 3, allocate, deallocate));
        unsigned char *live = pool_acquire(&pool);
        unsigned char *idle = pool_acquire(&pool);
        live[0] = 91;
        CHECK(pool_release(&pool, idle));
        CHECK(pool_trim_idle(&pool) == 32 && outstanding_count == 1);
        CHECK(live[0] == 91 && pool.stats.live_bytes == 32);
        CHECK(pool.stats.retained_bytes == 0 && pool.stats.frees == 1);
        CHECK(pool_trim_idle(&pool) == 0 && pool_capacity(&pool) == 96);
        CHECK(pool_acquire(&pool)); // freed slots can allocate again
        CHECK(pool_release(&pool, live));
        CHECK(pool_trim_idle(&pool) == 32);
        pool_destroy(&pool);
    }
    CHECK(outstanding_count == 0);
    pool_destroy(&zero_bytes);
    pool_destroy(&zero_blocks);
    pool_destroy(&overflow);
    puts("BUFFER_POOL_UNIT_PASS");
}
