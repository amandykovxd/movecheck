/* SPDX-License-Identifier: MIT
 *
 * Movement validation. Every check is expressed as displacement (game units)
 * beyond what the limits allow; see the comment in movecheck.h.
 */
#include "mc_internal.h"

#include <string.h>

#define MC_LIMIT_MAX 1e9
#define MC_MIN_VEL_DT 1e-3

void mc_move_config_default(mc_move_config *cfg)
{
    if (!cfg) return;
    memset(cfg, 0, sizeof *cfg);
    cfg->states[0].max_speed = 6.0;
    cfg->states[0].max_accel = 0.0;
    cfg->states[0].max_rise_speed = 10.0;
    cfg->states[0].max_fall_speed = 60.0;
    cfg->states[0].flags = 0;
    cfg->state_count = 1;
    cfg->up_axis = 2;
    cfg->speed_tolerance = 0.05;
    cfg->position_tolerance = 0.1;
    cfg->max_time_skew = 0.5;
    cfg->state_grace = 0.25;
    cfg->teleport_distance = 8.0;
    cfg->budget = 2.0;
    cfg->budget_recovery = 0.5;
    cfg->suspect_score = 0.5;
    cfg->max_jump_height = 2.0;
    cfg->max_air_time = 1.0;
    cfg->hover_penalty = 2.0;
    cfg->ground_epsilon = 0.05;
    cfg->max_coord = 1e7;
    cfg->max_time = 1e9;
}

static int nonneg(double x, double hi) { return mc_finite(x) && x >= 0.0 && x <= hi; }
static int positive(double x, double hi) { return mc_finite(x) && x > 0.0 && x <= hi; }

int mc_move_config_validate(const mc_move_config *cfg)
{
    uint32_t i;
    if (!cfg) return -1;
    if (cfg->state_count < 1 || cfg->state_count > MC_MAX_MOVE_STATES) return -1;
    if (cfg->up_axis > 2) return -1;
    for (i = 0; i < cfg->state_count; i++) {
        const mc_move_limits *l = &cfg->states[i];
        if (!nonneg(l->max_speed, MC_LIMIT_MAX)) return -1;
        if (!mc_finite(l->max_accel) || l->max_accel > MC_LIMIT_MAX) return -1;
        if (!nonneg(l->max_rise_speed, MC_LIMIT_MAX)) return -1;
        if (!nonneg(l->max_fall_speed, MC_LIMIT_MAX)) return -1;
    }
    if (!nonneg(cfg->speed_tolerance, 10.0)) return -1;
    if (!nonneg(cfg->position_tolerance, MC_LIMIT_MAX)) return -1;
    if (!nonneg(cfg->max_time_skew, 1e6)) return -1;
    if (!nonneg(cfg->state_grace, 1e6)) return -1;
    if (!positive(cfg->teleport_distance, MC_LIMIT_MAX)) return -1;
    if (!positive(cfg->budget, MC_LIMIT_MAX)) return -1;
    if (!nonneg(cfg->budget_recovery, MC_LIMIT_MAX)) return -1;
    if (!positive(cfg->suspect_score, 1.0)) return -1;
    if (!nonneg(cfg->max_jump_height, MC_LIMIT_MAX)) return -1;
    if (!nonneg(cfg->max_air_time, 1e6)) return -1;
    if (!nonneg(cfg->hover_penalty, MC_LIMIT_MAX)) return -1;
    if (!nonneg(cfg->ground_epsilon, MC_LIMIT_MAX)) return -1;
    if (!positive(cfg->max_coord, 1e12)) return -1;
    if (!positive(cfg->max_time, 1e12)) return -1;
    return 0;
}

void mc_move_init(mc_move_state *st, const mc_move_config *cfg)
{
    (void)cfg;
    if (!st) return;
    memset(st, 0, sizeof *st);
}

static double move_score(const mc_move_state *st, const mc_move_config *cfg)
{
    return mc_clamp01((st->speed_debt + st->vertical_debt + st->penalty_debt) / cfg->budget);
}

double mc_move_score(const mc_move_state *st, const mc_move_config *cfg)
{
    if (!st || !cfg) return 0.0;
    return move_score(st, cfg);
}

void mc_move_set_position(mc_move_state *st, const mc_move_config *cfg, const double pos[3])
{
    if (!st || !cfg || !pos || !st->initialized) return;
    if (!mc_in_range(pos[0], cfg->max_coord) || !mc_in_range(pos[1], cfg->max_coord) ||
        !mc_in_range(pos[2], cfg->max_coord))
        return;
    st->last_pos[0] = pos[0];
    st->last_pos[1] = pos[1];
    st->last_pos[2] = pos[2];
    st->has_vel = 0;
}

static int sample_valid(const mc_move_state *st, const mc_move_config *cfg,
                        const mc_move_sample *s)
{
    if (!mc_in_range(s->client_time, cfg->max_time)) return 0;
    if (!mc_in_range(s->server_time, cfg->max_time)) return 0;
    if (!mc_in_range(s->pos[0], cfg->max_coord)) return 0;
    if (!mc_in_range(s->pos[1], cfg->max_coord)) return 0;
    if (!mc_in_range(s->pos[2], cfg->max_coord)) return 0;
    if (s->state >= cfg->state_count) return 0;
    if (!mc_finite(s->extra_allowance) || s->extra_allowance < 0.0 ||
        s->extra_allowance > cfg->max_coord)
        return 0;
    if (st->initialized && s->server_time < st->last_server) return 0;
    return 1;
}

/* Limits in effect: during the grace window after a state change, take the
   more permissive of the old and new state. */
static mc_move_limits effective_limits(const mc_move_state *st, const mc_move_config *cfg,
                                       double now)
{
    mc_move_limits l = cfg->states[st->cur_state];
    if (st->prev_state != st->cur_state && now - st->state_change_time <= cfg->state_grace) {
        const mc_move_limits *p = &cfg->states[st->prev_state];
        l.max_speed = mc_max(l.max_speed, p->max_speed);
        if (l.max_accel <= 0.0 || p->max_accel <= 0.0)
            l.max_accel = 0.0; /* either side unchecked -> unchecked */
        else
            l.max_accel = mc_max(l.max_accel, p->max_accel);
        l.max_rise_speed = mc_max(l.max_rise_speed, p->max_rise_speed);
        l.max_fall_speed = mc_max(l.max_fall_speed, p->max_fall_speed);
        l.flags |= p->flags;
    }
    return l;
}

static void reset_reference(mc_move_state *st, const mc_move_sample *s, uint32_t up)
{
    st->last_client = s->client_time;
    st->last_server = s->server_time;
    st->last_pos[0] = s->pos[0];
    st->last_pos[1] = s->pos[1];
    st->last_pos[2] = s->pos[2];
    st->last_vel[0] = 0.0;
    st->last_vel[1] = 0.0;
    st->has_vel = 0;
    st->ground_height = s->pos[up];
    st->air_time = 0.0;
    st->rise_excess = 0.0;
    st->cur_state = s->state;
    st->prev_state = s->state;
    st->state_change_time = s->client_time;
}

mc_verdict mc_move_update(mc_move_state *st, const mc_move_config *cfg,
                          const mc_move_sample *s, mc_result *out)
{
    const uint32_t up = cfg ? cfg->up_axis : 2u;
    const uint32_t h0 = up == 0 ? 1u : 0u;
    const uint32_t h1 = up == 2 ? 1u : 2u;
    uint32_t reasons = 0;
    double score, dt, excess = 0.0, step_excess = 0.0; /* excess: penalty_debt input */
    double dx, dy, dz, hd, slack, tol;
    mc_move_limits L;
    mc_verdict v;

    if (!st || !cfg) return mc_emit(out, MC_VERDICT_SUSPECT, MC_REASON_INVALID_INPUT, 0.0);

    if (!s || !sample_valid(st, cfg, s)) {
        st->invalid++;
        st->reasons_seen |= MC_REASON_INVALID_INPUT;
        score = move_score(st, cfg);
        v = mc_verdict_max(mc_verdict_from_score(score, cfg->suspect_score), MC_VERDICT_SUSPECT);
        return mc_emit(out, v, MC_REASON_INVALID_INPUT, score);
    }

    st->samples++;
    if (!st->initialized || (s->flags & MC_SAMPLE_TELEPORT_OK)) {
        st->initialized = 1;
        reset_reference(st, s, up);
        score = move_score(st, cfg);
        return mc_emit(out, mc_verdict_from_score(score, cfg->suspect_score), 0, score);
    }

    if (s->client_time < st->last_client) {
        /* Reordered: a newer position is already the reference. */
        st->stale++;
        st->reasons_seen |= MC_REASON_STALE;
        score = move_score(st, cfg);
        return mc_emit(out, mc_verdict_from_score(score, cfg->suspect_score), MC_REASON_STALE, score);
    }

    /* Client-claimed elapsed time, capped by what the server actually saw
       plus a skew allowance, so a forged timestamp cannot buy distance. */
    dt = mc_min(s->client_time - st->last_client,
                (s->server_time - st->last_server) + cfg->max_time_skew);

    if (s->state != st->cur_state) {
        st->prev_state = st->cur_state;
        st->cur_state = s->state;
        st->state_change_time = s->client_time;
    }
    L = effective_limits(st, cfg, s->client_time);

    tol = 1.0 + cfg->speed_tolerance;
    slack = cfg->position_tolerance + s->extra_allowance;
    dx = s->pos[h0] - st->last_pos[h0];
    dy = s->pos[h1] - st->last_pos[h1];
    dz = s->pos[up] - st->last_pos[up];
    hd = sqrt(dx * dx + dy * dy);

    {   /* horizontal speed: signed term, debt floored at zero */
        const double term = hd - (L.max_speed * tol * dt + s->extra_allowance);
        if (term > 0.0) {
            step_excess += term;
            reasons |= MC_REASON_SPEED;
        }
        st->speed_debt = mc_min(mc_max(0.0, st->speed_debt + term), 2.0 * cfg->budget);
    }
    {   /* vertical speed */
        const double term = dz > 0.0 ? dz - (L.max_rise_speed * tol * dt + s->extra_allowance)
                                     : -dz - (L.max_fall_speed * tol * dt + s->extra_allowance);
        if (term > 0.0) {
            step_excess += term;
            reasons |= MC_REASON_VERTICAL;
        }
        st->vertical_debt = mc_min(mc_max(0.0, st->vertical_debt + term), 2.0 * cfg->budget);
    }

    if (L.max_accel > 0.0 && st->has_vel) {
        /* Deviation of this step from the previous velocity extrapolated
           over dt; a bounded acceleration a can deviate by at most a*dt^2. */
        const double ex0 = dx - st->last_vel[0] * dt;
        const double ex1 = dy - st->last_vel[1] * dt;
        const double dev = sqrt(ex0 * ex0 + ex1 * ex1);
        const double ex = dev - (L.max_accel * tol * dt * dt + slack);
        if (ex > 0.0) {
            excess += ex;
            reasons |= MC_REASON_ACCEL;
        }
    }
    if (dt >= MC_MIN_VEL_DT) {
        st->last_vel[0] = dx / dt;
        st->last_vel[1] = dy / dt;
        st->has_vel = 1;
    }

    if (cfg->hooks.segment_blocked && (hd > 0.0 || dz != 0.0)) {
        double from[3], to[3];
        int k;
        for (k = 0; k < 3; k++) {
            from[k] = st->last_pos[k];
            to[k] = s->pos[k];
        }
        if (cfg->hooks.segment_blocked(cfg->hooks.user, from, to)) {
            excess += sqrt(hd * hd + dz * dz);
            reasons |= MC_REASON_COLLISION;
        }
    }

    if (cfg->hooks.ground_distance) {
        if (L.flags & MC_STATE_ALLOW_FLIGHT) {
            st->ground_height = s->pos[up];
            st->air_time = 0.0;
            st->rise_excess = 0.0;
        } else {
            double p[3], gd;
            p[0] = s->pos[0];
            p[1] = s->pos[1];
            p[2] = s->pos[2];
            gd = cfg->hooks.ground_distance(cfg->hooks.user, p);
            if (mc_finite(gd) && gd >= 0.0 && gd <= cfg->ground_epsilon) {
                st->ground_height = s->pos[up];
                st->air_time = 0.0;
                st->rise_excess = 0.0;
            } else {
                const double jump_ex =
                    (s->pos[up] - st->ground_height) - (cfg->max_jump_height + slack);
                if (jump_ex > st->rise_excess) {
                    /* count only the new part, once per airtime */
                    excess += jump_ex - st->rise_excess;
                    st->rise_excess = jump_ex;
                    reasons |= MC_REASON_VERTICAL;
                }
                if (dz >= 0.0) {
                    const double before = st->air_time;
                    st->air_time += dt;
                    if (st->air_time > cfg->max_air_time) {
                        const double over = st->air_time - mc_max(before, cfg->max_air_time);
                        excess += cfg->hover_penalty * over;
                        reasons |= MC_REASON_HOVER;
                    }
                }
            }
        }
    }

    st->penalty_debt = mc_max(0.0, st->penalty_debt - cfg->budget_recovery * dt) + excess;
    /* Keep debts bounded so a flagged player can recover in finite time and
       the values stay finite under adversarial input. */
    st->penalty_debt = mc_min(st->penalty_debt, 2.0 * cfg->budget);

    st->last_client = s->client_time;
    st->last_server = s->server_time;
    st->last_pos[0] = s->pos[0];
    st->last_pos[1] = s->pos[1];
    st->last_pos[2] = s->pos[2];

    score = move_score(st, cfg);
    v = mc_verdict_from_score(score, cfg->suspect_score);
    if (step_excess > cfg->teleport_distance) {
        reasons |= MC_REASON_TELEPORT;
        st->teleports++;
        v = MC_VERDICT_VIOLATION;
    }
    st->reasons_seen |= reasons;
    return mc_emit(out, v, reasons, score);
}

/* Snapshots. */

#define MOVE_TAG 0x4d /* 'M' */
#define MOVE_LAYOUT 1

/* Nonzero if a checker running cfg can be in state s. Every condition here
   is one that the functions above maintain. */
static int move_state_valid(const mc_move_state *s, const mc_move_config *cfg)
{
    const uint32_t seen = s->reasons_seen;
    const uint32_t penalties = MC_REASON_ACCEL | MC_REASON_VERTICAL | MC_REASON_HOVER |
                               MC_REASON_COLLISION;
    const uint32_t known = MC_REASON_INVALID_INPUT | MC_REASON_STALE | MC_REASON_SPEED |
                           MC_REASON_TELEPORT | penalties;
    const double max_debt = 2.0 * cfg->budget;
    const double max_vel = 2.0 * cfg->max_coord / MC_MIN_VEL_DT;
    int k;

    if (s->initialized > 1 || s->has_vel > 1 || (seen & ~known)) return 0;
    if (!mc_counter_matches(s->invalid, seen, MC_REASON_INVALID_INPUT) ||
        !mc_counter_matches(s->stale, seen, MC_REASON_STALE) ||
        !mc_counter_matches(s->teleports, seen, MC_REASON_TELEPORT) ||
        s->samples > MC_COUNTER_MAX)
        return 0;

    if (!s->initialized) /* only invalid input so far, the rest is still 0 */
        return ((seen & ~MC_REASON_INVALID_INPUT) | s->samples | s->has_vel | s->cur_state |
                s->prev_state | mc_f64_bits(s->last_client) | mc_f64_bits(s->last_server) |
                mc_f64_bits(s->last_pos[0]) | mc_f64_bits(s->last_pos[1]) | mc_f64_bits(s->last_pos[2]) |
                mc_f64_bits(s->last_vel[0]) | mc_f64_bits(s->last_vel[1]) | mc_f64_bits(s->speed_debt) |
                mc_f64_bits(s->vertical_debt) | mc_f64_bits(s->penalty_debt) |
                mc_f64_bits(s->ground_height) | mc_f64_bits(s->air_time) | mc_f64_bits(s->rise_excess) |
                mc_f64_bits(s->state_change_time)) == 0;

    /* The first sample is neither stale nor a teleport. */
    if (s->samples < 1 + s->stale + s->teleports) return 0;

    /* These index cfg->states[]. */
    if (s->cur_state >= cfg->state_count || s->prev_state >= cfg->state_count) return 0;

    if (!mc_in_range(s->last_client, cfg->max_time) || !mc_in_range(s->last_server, cfg->max_time))
        return 0;
    /* A state change in the future would stretch the grace window. */
    if (!mc_between(s->state_change_time, -cfg->max_time, s->last_client)) return 0;
    for (k = 0; k < 3; k++)
        if (!mc_in_range(s->last_pos[k], cfg->max_coord)) return 0;
    if (!mc_in_range(s->ground_height, cfg->max_coord)) return 0;
    if (!mc_in_range(s->last_vel[0], max_vel) || !mc_in_range(s->last_vel[1], max_vel)) return 0;

    if (!mc_between(s->speed_debt, 0.0, max_debt) || !mc_between(s->vertical_debt, 0.0, max_debt) ||
        !mc_between(s->penalty_debt, 0.0, max_debt))
        return 0;
    /* Time in the air is part of the client time that has passed; the margin
       covers the rounding of billions of samples. */
    if (!mc_between(s->air_time, 0.0, (s->last_client + cfg->max_time) * (1.0 + 1e-6))) return 0;
    if (!mc_between(s->rise_excess, 0.0, 2.0 * cfg->max_coord)) return 0;

    /* Whatever raised one of these also raised a reason. */
    if (s->speed_debt > 0.0 && !(seen & MC_REASON_SPEED)) return 0;
    if (s->vertical_debt > 0.0 && !(seen & MC_REASON_VERTICAL)) return 0;
    if (s->penalty_debt > 0.0 && !(seen & penalties)) return 0;
    if (s->rise_excess > 0.0 && !(seen & MC_REASON_VERTICAL)) return 0;
    if (s->air_time > cfg->max_air_time && !(seen & MC_REASON_HOVER)) return 0;
    if (s->teleports && !(seen & (MC_REASON_SPEED | MC_REASON_VERTICAL))) return 0;
    return 1;
}

static void move_layout(mc_snapshot *b, mc_move_state *s, uint32_t *up_axis)
{
    mc_snapshot_u32(b, up_axis);
    mc_snapshot_f64(b, &s->last_client);
    mc_snapshot_f64(b, &s->last_server);
    mc_snapshot_f64(b, &s->last_pos[0]);
    mc_snapshot_f64(b, &s->last_pos[1]);
    mc_snapshot_f64(b, &s->last_pos[2]);
    mc_snapshot_f64(b, &s->last_vel[0]);
    mc_snapshot_f64(b, &s->last_vel[1]);
    mc_snapshot_f64(b, &s->speed_debt);
    mc_snapshot_f64(b, &s->vertical_debt);
    mc_snapshot_f64(b, &s->penalty_debt);
    mc_snapshot_f64(b, &s->ground_height);
    mc_snapshot_f64(b, &s->air_time);
    mc_snapshot_f64(b, &s->rise_excess);
    mc_snapshot_f64(b, &s->state_change_time);
    mc_snapshot_u32(b, &s->cur_state);
    mc_snapshot_u32(b, &s->prev_state);
    mc_snapshot_u32(b, &s->has_vel);
    mc_snapshot_u32(b, &s->initialized);
    mc_snapshot_u32(b, &s->reasons_seen);
    mc_snapshot_u64(b, &s->samples);
    mc_snapshot_u64(b, &s->invalid);
    mc_snapshot_u64(b, &s->stale);
    mc_snapshot_u64(b, &s->teleports);
}

size_t mc_move_state_serialized_size(const mc_move_state *st)
{
    return st ? MC_MOVE_STATE_SERIALIZED_SIZE : 0;
}

int mc_move_state_serialize(const mc_move_state *st, const mc_move_config *cfg,
                            uint8_t *buf, size_t size)
{
    mc_move_state s;
    mc_snapshot b;
    uint32_t up_axis;

    if (!st || !buf || size < MC_MOVE_STATE_SERIALIZED_SIZE) return -1;
    if (mc_move_config_validate(cfg) != 0 || !move_state_valid(st, cfg)) return -1;

    s = *st;
    up_axis = cfg->up_axis;
    buf[0] = MOVE_TAG;
    buf[1] = MOVE_LAYOUT;
    b.out = buf + 2;
    b.in = NULL;
    move_layout(&b, &s, &up_axis);
    return 0;
}

int mc_move_state_deserialize(mc_move_state *st, const mc_move_config *cfg,
                              const uint8_t *buf, size_t size)
{
    mc_move_state s;
    mc_snapshot b;
    uint32_t up_axis;

    if (!st || !buf || size != MC_MOVE_STATE_SERIALIZED_SIZE) return -1;
    if (buf[0] != MOVE_TAG || buf[1] != MOVE_LAYOUT) return -1;
    if (mc_move_config_validate(cfg) != 0) return -1;

    memset(&s, 0, sizeof s);
    b.out = NULL;
    b.in = buf + 2;
    move_layout(&b, &s, &up_axis);
    /* last_vel and ground_height mean something else with another up axis. */
    if (up_axis != cfg->up_axis || !move_state_valid(&s, cfg)) return -1;
    *st = s;
    return 0;
}
