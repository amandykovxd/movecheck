/* SPDX-License-Identifier: MIT
 *
 * libFuzzer target for all three update functions. The input is decoded as
 * a stream of operations; values are either raw IEEE-754 bit patterns
 * (NaN, inf, subnormals, huge magnitudes) or small deltas from the previous
 * value so the fuzzer can also reach deep, realistic states (reordering,
 * duplicates, bursts). After every call the outputs and state are checked
 * for invariants; any violation aborts.
 */
#include "movecheck/movecheck.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

typedef struct reader {
    const uint8_t *p;
    size_t n;
} reader;

static uint8_t rd_u8(reader *r)
{
    uint8_t v = 0;
    if (r->n) {
        v = *r->p++;
        r->n--;
    }
    return v;
}

static double rd_raw(reader *r)
{
    uint64_t bits = 0;
    double d;
    int i;
    for (i = 0; i < 8; i++) bits = (bits << 8) | rd_u8(r);
    memcpy(&d, &bits, sizeof d);
    return d;
}

/* Either a raw double or prev + small signed delta. */
static double rd_val(reader *r, double prev, double scale)
{
    uint8_t mode = rd_u8(r);
    if ((mode & 3u) == 0) return rd_raw(r);
    {
        int16_t q = (int16_t)(((uint16_t)rd_u8(r) << 8) | rd_u8(r));
        return prev + (double)q * scale * (double)(mode >> 2);
    }
}

#include <stdio.h>

static void require_at(int cond, const char *expr, int line)
{
    if (!cond) {
        fprintf(stderr, "fuzz_update.c:%d: invariant failed: %s\n", line, expr);
        abort();
    }
}
#define require(c) require_at((c) ? 1 : 0, #c, __LINE__)

static void check_result(const mc_result *res, mc_verdict ret)
{
    const uint32_t known = (1u << 10) - 1u;
    require(ret == res->verdict);
    require(res->verdict == MC_VERDICT_OK || res->verdict == MC_VERDICT_SUSPECT ||
            res->verdict == MC_VERDICT_VIOLATION);
    require(isfinite(res->score) && res->score >= 0.0 && res->score <= 1.0);
    require((res->reasons & ~known) == 0);
}

/* Hook behaviour is also driven by the input. */
typedef struct hook_ctx {
    reader *r;
} hook_ctx;

static double fz_ground(void *user, const double pos[3])
{
    hook_ctx *h = (hook_ctx *)user;
    uint8_t m = rd_u8(h->r);
    require(isfinite(pos[0]) && isfinite(pos[1]) && isfinite(pos[2]));
    switch (m & 3u) {
    case 0: return pos[2];
    case 1: return -1.0;
    case 2: return NAN;
    default: return rd_raw(h->r);
    }
}

static int fz_blocked(void *user, const double from[3], const double to[3])
{
    hook_ctx *h = (hook_ctx *)user;
    require(isfinite(from[0]) && isfinite(to[0]));
    return rd_u8(h->r) & 1;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    reader r;
    hook_ctx hc;
    mc_clock_config cc;
    mc_move_config mcfg;
    mc_rate_config rc;
    mc_clock_state cs;
    mc_move_state ms;
    mc_rate_state rs;
    double ct = 0.0, st = 0.0, pos[3] = {0, 0, 0}, rt = 0.0;
    uint8_t setup;
    int ops = 0;

    r.p = data;
    r.n = size;
    hc.r = &r;

    mc_clock_config_default(&cc);
    mc_move_config_default(&mcfg);
    mc_rate_config_default(&rc);

    setup = rd_u8(&r);
    if (setup & 1u) { /* fuzzed configs; fall back to defaults if invalid */
        mc_clock_config c2 = cc;
        mc_rate_config r2 = rc;
        mc_move_config m2 = mcfg;
        c2.credit_cap = rd_raw(&r);
        c2.drift_tolerance = rd_raw(&r);
        if (mc_clock_config_validate(&c2) == 0) cc = c2;
        r2.min_interval = rd_raw(&r);
        r2.tolerance = rd_raw(&r);
        if (mc_rate_config_validate(&r2) == 0) rc = r2;
        m2.states[0].max_speed = rd_raw(&r);
        m2.states[0].max_accel = rd_raw(&r);
        m2.budget = rd_raw(&r);
        m2.up_axis = rd_u8(&r) % 4u;
        if (mc_move_config_validate(&m2) == 0) mcfg = m2;
    }
    if (setup & 2u) mcfg.hooks.ground_distance = fz_ground;
    if (setup & 4u) mcfg.hooks.segment_blocked = fz_blocked;
    if (setup & 8u) {
        mcfg.state_count = 2;
        mcfg.states[1] = mcfg.states[0];
        mcfg.states[1].flags = MC_STATE_ALLOW_FLIGHT;
    }
    mcfg.hooks.user = &hc;
    require(mc_clock_config_validate(&cc) == 0);
    require(mc_move_config_validate(&mcfg) == 0);
    require(mc_rate_config_validate(&rc) == 0);

    mc_clock_init(&cs, &cc);
    mc_move_init(&ms, &mcfg);
    mc_rate_init(&rs, &rc);

    while (r.n > 0 && ops++ < 4096) {
        uint8_t op = rd_u8(&r);
        mc_result res;
        mc_verdict v;
        switch (op % 4u) {
        case 0:
            ct = rd_val(&r, ct, 1.0 / 1024.0);
            st = rd_val(&r, st, 1.0 / 1024.0);
            v = mc_clock_update(&cs, &cc, ct, st, &res);
            check_result(&res, v);
            require(cs.credit >= -cc.credit_cap && cs.credit <= cc.credit_cap);
            require(isfinite(cs.rate));
            require(isfinite(mc_clock_score(&cs, &cc)));
            break;
        case 1: {
            mc_move_sample s;
            memset(&s, 0, sizeof s);
            ct = rd_val(&r, ct, 1.0 / 1024.0);
            st = rd_val(&r, st, 1.0 / 1024.0);
            pos[0] = rd_val(&r, pos[0], 1.0 / 256.0);
            pos[1] = rd_val(&r, pos[1], 1.0 / 256.0);
            pos[2] = rd_val(&r, pos[2], 1.0 / 256.0);
            s.client_time = ct;
            s.server_time = st;
            memcpy(s.pos, pos, sizeof pos);
            s.state = rd_u8(&r) % 3u;
            s.flags = (rd_u8(&r) & 0x0f) == 0 ? MC_SAMPLE_TELEPORT_OK : 0u;
            s.extra_allowance = (op & 0x80) ? rd_raw(&r) : 0.0;
            v = mc_move_update(&ms, &mcfg, &s, &res);
            check_result(&res, v);
            require(isfinite(ms.speed_debt) && ms.speed_debt >= 0.0 && ms.speed_debt <= 2.0 * mcfg.budget);
            require(isfinite(ms.vertical_debt) && ms.vertical_debt >= 0.0 && ms.vertical_debt <= 2.0 * mcfg.budget);
            require(isfinite(ms.penalty_debt) && ms.penalty_debt >= 0.0 && ms.penalty_debt <= 2.0 * mcfg.budget);
            require(isfinite(ms.last_vel[0]) && isfinite(ms.last_vel[1]));
            require(isfinite(ms.air_time) && isfinite(ms.rise_excess));
            break;
        }
        case 2:
            rt = rd_val(&r, rt, 1.0 / 4096.0);
            v = mc_rate_update(&rs, &rc, rt, &res);
            check_result(&res, v);
            require(isfinite(rs.tat) && isfinite(rs.debt));
            require(rs.debt >= 0.0 && rs.debt <= 2.0 * rc.budget);
            break;
        default:
            if (op & 0x10) {
                double p[3];
                p[0] = rd_raw(&r);
                p[1] = rd_raw(&r);
                p[2] = rd_raw(&r);
                mc_move_set_position(&ms, &mcfg, p);
                require(fabs(ms.last_pos[0]) <= mcfg.max_coord &&
                        fabs(ms.last_pos[1]) <= mcfg.max_coord &&
                        fabs(ms.last_pos[2]) <= mcfg.max_coord);
            } else if (op & 0x20) {
                ct = rd_val(&r, ct, 1.0 / 1024.0);
                st = rd_val(&r, st, 1.0 / 1024.0);
                if (mc_clock_resync(&cs, &cc, ct, st) == 0) {
                    require(cs.initialized && cs.credit == cc.credit_cap);
                    require(cs.last_client == ct && cs.last_server == st);
                }
                require(cs.credit >= -cc.credit_cap && cs.credit <= cc.credit_cap);
                require(isfinite(mc_clock_score(&cs, &cc)));
            } else {
                (void)mc_reason_name((uint32_t)rd_u8(&r) << (op & 7u));
                (void)mc_verdict_name((mc_verdict)(op >> 4));
            }
            break;
        }
    }
    return 0;
}
