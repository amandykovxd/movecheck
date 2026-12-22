/* SPDX-License-Identifier: MIT */
#ifndef MC_INTERNAL_H
#define MC_INTERNAL_H

#include <math.h>
#include <string.h>
#include "movecheck/movecheck.h"

static inline int mc_finite(double x) { return isfinite(x) != 0; }

/* Finite and |x| <= limit. */
static inline int mc_in_range(double x, double limit)
{
    return mc_finite(x) && x <= limit && x >= -limit;
}

static inline double mc_min(double a, double b) { return a < b ? a : b; }
static inline double mc_max(double a, double b) { return a > b ? a : b; }

static inline double mc_clamp01(double x)
{
    if (!(x > 0.0)) return 0.0; /* also maps NaN to 0 */
    return x < 1.0 ? x : 1.0;
}

static inline mc_verdict mc_verdict_from_score(double score, double suspect)
{
    if (score >= 1.0) return MC_VERDICT_VIOLATION;
    if (score >= suspect) return MC_VERDICT_SUSPECT;
    return MC_VERDICT_OK;
}

static inline mc_verdict mc_verdict_max(mc_verdict a, mc_verdict b)
{
    return a > b ? a : b;
}

static inline mc_verdict mc_emit(mc_result *out, mc_verdict v, uint32_t reasons,
                                 double score)
{
    if (out) {
        out->verdict = v;
        out->reasons = reasons;
        out->score = score;
    }
    return v;
}

/* Snapshots (mc_*_state_serialize and mc_*_state_deserialize). */

static inline uint64_t mc_f64_bits(double x)
{
    uint64_t bits;
    memcpy(&bits, &x, sizeof bits);
    return bits;
}

/* Goes through the fields of a snapshot in order, writing or reading them,
   so that each layout is written down only once. */
typedef struct mc_snapshot {
    uint8_t *out;      /* serializing; NULL when deserializing */
    const uint8_t *in; /* deserializing */
} mc_snapshot;

static inline void mc_snapshot_u32(mc_snapshot *b, uint32_t *v)
{
    int i;
    if (b->out) {
        for (i = 0; i < 4; i++) *b->out++ = (uint8_t)(*v >> (8 * i));
    } else {
        *v = 0;
        for (i = 0; i < 4; i++) *v |= (uint32_t)*b->in++ << (8 * i);
    }
}

static inline void mc_snapshot_u64(mc_snapshot *b, uint64_t *v)
{
    int i;
    if (b->out) {
        for (i = 0; i < 8; i++) *b->out++ = (uint8_t)(*v >> (8 * i));
    } else {
        *v = 0;
        for (i = 0; i < 8; i++) *v |= (uint64_t)*b->in++ << (8 * i);
    }
}

static inline void mc_snapshot_f64(mc_snapshot *b, double *v)
{
    uint64_t bits = mc_f64_bits(*v);
    mc_snapshot_u64(b, &bits);
    memcpy(v, &bits, sizeof bits);
}

/* lo <= x <= hi. False for NaN, and for infinities if lo and hi are finite. */
static inline int mc_between(double x, double lo, double hi) { return x >= lo && x <= hi; }

/* No counter gets this far: a million calls per second take 285 years. The
   limit keeps sums of counters from wrapping and exact as a double. */
#define MC_COUNTER_MAX ((uint64_t)1 << 53)

/* A counter that is only ever incremented together with raising one of the
   reasons in bits, and those reasons only with it. */
static inline int mc_counter_matches(uint64_t count, uint32_t reasons_seen, uint32_t bits)
{
    return count <= MC_COUNTER_MAX && (count != 0) == ((reasons_seen & bits) != 0);
}

#endif
