/* SPDX-License-Identifier: MIT
 *
 * Small deterministic PRNG (splitmix64 seeding + xoshiro256**) shared by the
 * simulator, the property tests and the fuzz smoke driver. Not part of the
 * library API.
 */
#ifndef MC_PRNG_H
#define MC_PRNG_H

#include <stdint.h>

typedef struct mc_prng {
    uint64_t s[4];
} mc_prng;

static inline uint64_t mc_prng_splitmix(uint64_t *x)
{
    uint64_t z = (*x += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

static inline void mc_prng_seed(mc_prng *r, uint64_t seed)
{
    int i;
    for (i = 0; i < 4; i++) r->s[i] = mc_prng_splitmix(&seed);
}

static inline uint64_t mc_prng_rotl(uint64_t x, int k) { return (x << k) | (x >> (64 - k)); }

static inline uint64_t mc_prng_next(mc_prng *r)
{
    uint64_t *s = r->s;
    const uint64_t result = mc_prng_rotl(s[1] * 5, 7) * 9;
    const uint64_t t = s[1] << 17;
    s[2] ^= s[0];
    s[3] ^= s[1];
    s[1] ^= s[2];
    s[0] ^= s[3];
    s[2] ^= t;
    s[3] = mc_prng_rotl(s[3], 45);
    return result;
}

/* Uniform in [0, 1). */
static inline double mc_prng_unit(mc_prng *r)
{
    return (double)(mc_prng_next(r) >> 11) * (1.0 / 9007199254740992.0);
}

/* Uniform in [lo, hi). */
static inline double mc_prng_range(mc_prng *r, double lo, double hi)
{
    return lo + (hi - lo) * mc_prng_unit(r);
}

#endif
