/* SPDX-License-Identifier: MIT */
#ifndef MC_INTERNAL_H
#define MC_INTERNAL_H

#include <math.h>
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

#endif
