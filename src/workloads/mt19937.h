#ifndef WORKLOAD_MT19937_H
#define WORKLOAD_MT19937_H
#include <stddef.h>
#include <stdint.h>

/* Same 32-bit MT19937 and seed expansion as std::mt19937. Keeping this
 * sequence preserves existing workload fingerprints and benchmark inputs. */
typedef struct { uint32_t state[624]; size_t index; } mt19937_t;
static inline void mt19937_seed(mt19937_t *rng, uint32_t seed) {
    rng->state[0] = seed;
    for (uint32_t i = 1; i < 624; ++i)
        rng->state[i] = UINT32_C(1812433253) * (rng->state[i - 1] ^ (rng->state[i - 1] >> 30)) + i;
    rng->index = 624;
}
static inline uint32_t mt19937_next(mt19937_t *rng) {
    if (rng->index == 624) {
        for (size_t i = 0; i < 624; ++i) {
            uint32_t y = (rng->state[i] & UINT32_C(0x80000000)) |
                         (rng->state[(i + 1) % 624] & UINT32_C(0x7fffffff));
            rng->state[i] = rng->state[(i + 397) % 624] ^ (y >> 1) ^
                            ((y & 1) ? UINT32_C(0x9908b0df) : 0);
        }
        rng->index = 0;
    }
    uint32_t value = rng->state[rng->index++];
    value ^= value >> 11;
    value ^= (value << 7) & UINT32_C(0x9d2c5680);
    value ^= (value << 15) & UINT32_C(0xefc60000);
    return value ^ (value >> 18);
}
#endif
