/* SPDX-License-Identifier: MIT
 *
 * libFuzzer target for all three update functions (mc_rate both without and
 * with the reorder window). The input is decoded as a stream of operations;
 * values are either raw IEEE-754 bit patterns (NaN, inf, subnormals, huge
 * magnitudes) or small deltas from the previous value so the fuzzer can also
 * reach deep, realistic states (reordering, duplicates, bursts). After every
 * call the outputs and state are checked for invariants; any violation
 * aborts.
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

/* Reorder window state: the remembered times are finite and ascending, and
   replaying GCRA over them from recent_tat accepts every one of them and
   gives back tat exactly. That replay is what the window relies on to
   check a late action, so the accepted actions always conform. */
static void check_rate_window(const mc_rate_state *s, const mc_rate_config *c)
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

static int rate_window_has(const mc_rate_state *s, double t)
{
    uint32_t i;
    for (i = 0; i < s->recent_count; i++)
        if (s->recent[i] == t) return 1;
    return 0;
}

/* Every time the windowed checker accepted in the current input (at most
   4096 operations of at most 64 actions each). */
static double g_accepted[4096 * 64];
static size_t g_n_accepted;

static int cmp_double(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : (x > y ? 1 : 0);
}

/* The guarantee itself, checked from scratch at the end of the input: all
   accepted times, sorted, conform to GCRA(min_interval, tolerance), and
   replaying them gives the checker's tat exactly. */
static void check_rate_accepted(const mc_rate_state *s, const mc_rate_config *c)
{
    size_t i;
    double tat;
    if (g_n_accepted == 0) return;
    qsort(g_accepted, g_n_accepted, sizeof g_accepted[0], cmp_double);
    tat = g_accepted[0];
    for (i = 0; i < g_n_accepted; i++) {
        require(!(g_accepted[i] < tat - c->tolerance));
        tat = (g_accepted[i] > tat ? g_accepted[i] : tat) + c->min_interval;
    }
    require(tat == s->tat);
}

/* The same rate config twice, the second with the reorder window on, fed
   the same action times. */
typedef struct rate_pair {
    mc_rate_config cfg, wcfg;
    mc_rate_state plain, window;
    int in_order; /* no valid time so far was older than an earlier one */
} rate_pair;

static void fuzz_rate(rate_pair *p, double t)
{
    mc_result res, resw;
    mc_verdict v, vw;
    if (p->plain.initialized && isfinite(t) && t <= p->cfg.max_time && t >= -p->cfg.max_time &&
        t < p->plain.last_time)
        p->in_order = 0;
    v = mc_rate_update(&p->plain, &p->cfg, t, &res);
    check_result(&res, v);
    require(isfinite(p->plain.tat) && isfinite(p->plain.debt));
    require(p->plain.debt >= 0.0 && p->plain.debt <= 2.0 * p->cfg.budget);
    require(isfinite(mc_rate_score(&p->plain, &p->cfg)));
    vw = mc_rate_update(&p->window, &p->wcfg, t, &resw);
    check_result(&resw, vw);
    check_rate_window(&p->window, &p->wcfg);
    if (resw.reasons == 0) {
        /* remembered, unless a full history forgot it at once */
        require(rate_window_has(&p->window, t) || t < p->window.recent[0]);
        require(g_n_accepted < sizeof g_accepted / sizeof g_accepted[0]);
        g_accepted[g_n_accepted++] = t;
    }
    if (p->in_order) { /* in time order the window changes nothing */
        require(resw.verdict == res.verdict && resw.reasons == res.reasons &&
                resw.score == res.score);
        require(p->window.tat == p->plain.tat && p->window.debt == p->plain.debt &&
                p->window.reordered == 0);
    }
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
    rate_pair rp;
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
    rp.cfg = rc;
    rp.wcfg = rc;
    rp.wcfg.reorder_window = 0.5;
    if (setup & 16u) {
        mc_rate_config w2 = rp.wcfg;
        w2.reorder_window = (setup & 32u) ? rd_raw(&r) : (double)rd_u8(&r) / 16.0;
        if (mc_rate_config_validate(&w2) == 0 && w2.reorder_window > 0.0) rp.wcfg = w2;
    }
    require(mc_clock_config_validate(&cc) == 0);
    require(mc_move_config_validate(&mcfg) == 0);
    require(mc_rate_config_validate(&rp.cfg) == 0);
    require(mc_rate_config_validate(&rp.wcfg) == 0 && rp.wcfg.reorder_window > 0.0);

    mc_clock_init(&cs, &cc);
    mc_move_init(&ms, &mcfg);
    mc_rate_init(&rp.plain, &rp.cfg);
    mc_rate_init(&rp.window, &rp.wcfg);
    rp.in_order = 1;
    g_n_accepted = 0;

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
            fuzz_rate(&rp, rt);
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
            } else if (op & 0x40) {
                /* A burst of rate actions spaced around min_interval, some
                   of them late, so that the reorder history fills up and
                   the window is exercised with a full history too. */
                const int count = 1 + rd_u8(&r) % 64;
                int k;
                for (k = 0; k < count; k++) {
                    const uint8_t b = rd_u8(&r);
                    rt += rp.cfg.min_interval * (double)(b >> 2) / 16.0;
                    if ((b & 3u) == 0)
                        fuzz_rate(&rp, rt - rp.cfg.min_interval * (double)(rd_u8(&r) % 16u) / 4.0);
                    else
                        fuzz_rate(&rp, rt);
                }
            } else {
                (void)mc_reason_name((uint32_t)rd_u8(&r) << (op & 7u));
                (void)mc_verdict_name((mc_verdict)(op >> 4));
            }
            break;
        }
    }
    check_rate_accepted(&rp.window, &rp.wcfg);
    return 0;
}
