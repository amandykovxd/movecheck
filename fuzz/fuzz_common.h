/* SPDX-License-Identifier: MIT
 *
 * Shared by the fuzz targets: decoding values from the input, and the
 * invariants that hold after every update.
 */
#ifndef MC_FUZZ_COMMON_H
#define MC_FUZZ_COMMON_H

#include "movecheck/movecheck.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

typedef struct reader {
    const uint8_t *p;
    size_t n;
} reader;

static inline uint8_t rd_u8(reader *r)
{
    uint8_t v = 0;
    if (r->n) {
        v = *r->p++;
        r->n--;
    }
    return v;
}

static inline double rd_raw(reader *r)
{
    uint64_t bits = 0;
    double d;
    int i;
    for (i = 0; i < 8; i++) bits = (bits << 8) | rd_u8(r);
    memcpy(&d, &bits, sizeof d);
    return d;
}

/* Either a raw double or prev + small signed delta. */
static inline double rd_val(reader *r, double prev, double scale)
{
    uint8_t mode = rd_u8(r);
    if ((mode & 3u) == 0) return rd_raw(r);
    {
        int16_t q = (int16_t)(((uint16_t)rd_u8(r) << 8) | rd_u8(r));
        return prev + (double)q * scale * (double)(mode >> 2);
    }
}

static inline void require_at(int cond, const char *expr, const char *file, int line)
{
    if (!cond) {
        fprintf(stderr, "%s:%d: invariant failed: %s\n", file, line, expr);
        abort();
    }
}
#define require(c) require_at((c) ? 1 : 0, #c, __FILE__, __LINE__)

static inline void check_result(const mc_result *res, mc_verdict ret)
{
    const uint32_t known = (1u << 10) - 1u;
    require(ret == res->verdict);
    require(res->verdict == MC_VERDICT_OK || res->verdict == MC_VERDICT_SUSPECT ||
            res->verdict == MC_VERDICT_VIOLATION);
    require(isfinite(res->score) && res->score >= 0.0 && res->score <= 1.0);
    require((res->reasons & ~known) == 0);
}

/* Reorder window state: the remembered times are finite and ascending, and
   replaying GCRA over them from recent_tat accepts every one of them and
   gives back tat exactly. That replay is what the window relies on to
   check a late action, so the accepted actions always conform. */
static inline void check_rate_window(const mc_rate_state *s, const mc_rate_config *c)
{
    uint32_t i;
    double tat;
    require(isfinite(s->tat) && isfinite(s->debt) && isfinite(s->recent_tat));
    require(s->debt >= 0.0 && s->debt <= 2.0 * c->budget);
    require(s->recent_count <= MC_RATE_HISTORY);
    require(s->reordered <= s->events);
    if (!s->initialized) return;
    require(s->recent_count > 0);
    tat = s->recent_tat;
    for (i = 0; i < s->recent_count; i++) {
        require(isfinite(s->recent[i]));
        require(i == 0 || s->recent[i - 1] <= s->recent[i]);
        require(!(s->recent[i] < tat - c->tolerance));
        tat = (s->recent[i] > tat ? s->recent[i] : tat) + c->min_interval;
    }
    require(tat == s->tat);
    require(s->recent[s->recent_count - 1] <= s->last_time);
}

static inline int cmp_double(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : (x > y ? 1 : 0);
}

#endif
