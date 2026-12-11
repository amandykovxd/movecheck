/* SPDX-License-Identifier: MIT */
#include "movecheck/movecheck.h"
#include "mc_test.h"
#include "mc_prng.h"

#include <string.h>

#define TICK (1.0 / 60.0)

enum { WALK = 0, SPRINT = 1, VEHICLE = 2 };

static void three_state_config(mc_move_config *c)
{
    mc_move_config_default(c);
    c->state_count = 3;
    c->states[WALK] = c->states[0];
    c->states[SPRINT] = c->states[0];
    c->states[SPRINT].max_speed = 9.0;
    c->states[VEHICLE] = c->states[0];
    c->states[VEHICLE].max_speed = 40.0;
    c->states[VEHICLE].flags = MC_STATE_ALLOW_FLIGHT;
}

static mc_move_sample sample(double t, double x, double y, double z, uint32_t state)
{
    mc_move_sample s;
    memset(&s, 0, sizeof s);
    s.client_time = t;
    s.server_time = t + 0.05;
    s.pos[0] = x;
    s.pos[1] = y;
    s.pos[2] = z;
    s.state = state;
    return s;
}

/* Walk in +x at `speed` for `seconds`. Returns first violation time or -1. */
static double run_straight(const mc_move_config *c, double speed, double seconds,
                           uint32_t *reasons_seen)
{
    mc_move_state st;
    double first = -1.0;
    int i, n = (int)(seconds / TICK);
    mc_move_init(&st, c);
    for (i = 0; i <= n; i++) {
        mc_result r;
        mc_move_sample s = sample(i * TICK, speed * i * TICK, 0.0, 0.0, 0);
        mc_move_update(&st, c, &s, &r);
        if (r.verdict == MC_VERDICT_VIOLATION && first < 0.0) first = s.client_time;
    }
    if (reasons_seen) *reasons_seen = st.reasons_seen;
    return first;
}

static void test_config_validate(void)
{
    mc_move_config c;
    mc_move_config_default(&c);
    CHECK(mc_move_config_validate(&c) == 0);
    CHECK(mc_move_config_validate(NULL) == -1);
    c.state_count = 0;
    CHECK(mc_move_config_validate(&c) == -1);
    c.state_count = MC_MAX_MOVE_STATES + 1;
    CHECK(mc_move_config_validate(&c) == -1);
    mc_move_config_default(&c);
    c.up_axis = 3;
    CHECK(mc_move_config_validate(&c) == -1);
    mc_move_config_default(&c);
    c.states[0].max_speed = -1.0;
    CHECK(mc_move_config_validate(&c) == -1);
    mc_move_config_default(&c);
    c.budget = 0.0;
    CHECK(mc_move_config_validate(&c) == -1);
    mc_move_config_default(&c);
    c.teleport_distance = NAN;
    CHECK(mc_move_config_validate(&c) == -1);
    three_state_config(&c);
    CHECK(mc_move_config_validate(&c) == 0);
}

static void test_walk_at_limit_ok(void)
{
    mc_move_config c;
    uint32_t seen;
    mc_move_config_default(&c);
    CHECK(run_straight(&c, 6.0, 30.0, &seen) < 0.0);
    CHECK(seen == 0);
    CHECK(run_straight(&c, 6.0 * 1.04, 30.0, &seen) < 0.0);
}

static void test_speed_cheat_detect_time(void)
{
    mc_move_config c;
    double t, expected;
    uint32_t seen;
    mc_move_config_default(&c);
    /* Overshoot rate is (1.3 - 1.05) * 6 = 1.5 units/s; budget 2 -> 1.33 s. */
    t = run_straight(&c, 6.0 * 1.3, 10.0, &seen);
    expected = c.budget / ((1.3 - 1.0 - c.speed_tolerance) * 6.0);
    CHECK(t > 0.0);
    CHECK(fabs(t - expected) <= 2.0 * TICK);
    CHECK(seen & MC_REASON_SPEED);
    CHECK(!(seen & MC_REASON_TELEPORT));
}

static void test_teleport_immediate(void)
{
    mc_move_config c;
    mc_move_state st;
    mc_result r;
    mc_move_sample s;
    mc_move_config_default(&c);
    mc_move_init(&st, &c);
    s = sample(0.0, 0, 0, 0, 0);
    mc_move_update(&st, &c, &s, &r);
    s = sample(TICK, 20.0, 0, 0, 0);
    mc_move_update(&st, &c, &s, &r);
    CHECK(r.verdict == MC_VERDICT_VIOLATION);
    CHECK(r.reasons & MC_REASON_TELEPORT);
    CHECK(st.teleports == 1);
}

static void test_teleport_ok_flag_and_set_position(void)
{
    mc_move_config c;
    mc_move_state st;
    mc_result r;
    mc_move_sample s;
    double p[3] = {0.0, 0.0, 0.0};
    mc_move_config_default(&c);
    mc_move_init(&st, &c);
    s = sample(0.0, 0, 0, 0, 0);
    mc_move_update(&st, &c, &s, &r);
    s = sample(TICK, 500.0, 0, 0, 0);
    s.flags = MC_SAMPLE_TELEPORT_OK;
    mc_move_update(&st, &c, &s, &r);
    CHECK(r.verdict == MC_VERDICT_OK && r.reasons == 0);
    s = sample(2 * TICK, 500.05, 0, 0, 0);
    mc_move_update(&st, &c, &s, &r);
    CHECK(r.verdict == MC_VERDICT_OK);

    /* Server rejects a move and rubber-bands the player. */
    s = sample(3 * TICK, 530.0, 0, 0, 0);
    mc_move_update(&st, &c, &s, &r);
    CHECK(r.reasons & MC_REASON_TELEPORT);
    p[0] = 500.05;
    mc_move_set_position(&st, &c, p);
    s = sample(4 * TICK, 500.1, 0, 0, 0);
    mc_move_update(&st, &c, &s, &r);
    CHECK(!(r.reasons & MC_REASON_TELEPORT));
}

static void test_extra_allowance(void)
{
    mc_move_config c;
    mc_move_state st;
    mc_result r;
    mc_move_sample s;
    mc_move_config_default(&c);
    mc_move_init(&st, &c);
    s = sample(0.0, 0, 0, 0, 0);
    mc_move_update(&st, &c, &s, &r);
    s = sample(TICK, 12.0, 0, 0, 0); /* knockback of 12 units */
    s.extra_allowance = 12.0;
    mc_move_update(&st, &c, &s, &r);
    CHECK(r.verdict == MC_VERDICT_OK);
    CHECK(r.reasons == 0);
}

static void test_state_grace(void)
{
    /* Client switches walk->sprint; the server learns about it late and
       keeps reporting the old state for a moment. The reverse case (server
       already sprint, client decelerating) is always fine. */
    mc_move_config c;
    mc_move_state st;
    mc_result r;
    int i;
    double x = 0.0;
    three_state_config(&c);
    c.budget = 0.3;
    mc_move_init(&st, &c);
    for (i = 0; i < 120; i++) {
        mc_move_sample s;
        /* sprinting from t=1s; server switches state to SPRINT at 1.0s
           but goes back to WALK at 1.5s while the client still sprints for
           0.2s (within state_grace=0.25) */
        double t = i * TICK;
        uint32_t state = (t >= 1.0 && t < 1.5) ? SPRINT : WALK;
        double speed = (t >= 1.0 && t < 1.7) ? 9.0 : 6.0;
        if (i > 0) x += speed * TICK;
        s = sample(t, x, 0, 0, state);
        mc_move_update(&st, &c, &s, &r);
        CHECK(r.verdict != MC_VERDICT_VIOLATION);
    }
    /* Same thing without grace is flagged. */
    c.state_grace = 0.0;
    mc_move_init(&st, &c);
    x = 0.0;
    {
        int flagged = 0;
        for (i = 0; i < 120; i++) {
            mc_move_sample s;
            double t = i * TICK;
            uint32_t state = (t >= 1.0 && t < 1.5) ? SPRINT : WALK;
            double speed = (t >= 1.0 && t < 1.7) ? 9.0 : 6.0;
            if (i > 0) x += speed * TICK;
            s = sample(t, x, 0, 0, state);
            mc_move_update(&st, &c, &s, &r);
            if (r.verdict == MC_VERDICT_VIOLATION) flagged = 1;
        }
        CHECK(flagged);
    }
}

static void test_forged_dt_is_clamped(void)
{
    /* Client claims 10 s elapsed while the server saw 16 ms. */
    mc_move_config c;
    mc_move_state st;
    mc_result r;
    mc_move_sample s;
    mc_move_config_default(&c);
    mc_move_init(&st, &c);
    s = sample(0.0, 0, 0, 0, 0);
    mc_move_update(&st, &c, &s, &r);
    s = sample(10.0, 50.0, 0, 0, 0);
    s.server_time = 0.05 + TICK;
    mc_move_update(&st, &c, &s, &r);
    CHECK(r.verdict == MC_VERDICT_VIOLATION);
    CHECK(r.reasons & MC_REASON_TELEPORT);
}

static void test_acceleration(void)
{
    mc_move_config c;
    mc_move_state st;
    mc_result r;
    int i;
    double x = 0.0;
    uint32_t seen = 0;
    mc_move_config_default(&c);
    c.states[0].max_accel = 20.0;
    mc_move_init(&st, &c);
    /* Accelerate at 15 u/s^2 from 0 to 6: fine. */
    for (i = 0; i < 60; i++) {
        mc_move_sample s;
        double t = i * TICK;
        double v = 15.0 * t < 6.0 ? 15.0 * t : 6.0;
        x += v * TICK;
        s = sample(t, x, 0, 0, 0);
        mc_move_update(&st, &c, &s, &r);
        seen |= r.reasons;
    }
    CHECK(!(seen & MC_REASON_ACCEL));
    /* Instant reversal from +6 to -6 at 60 Hz: deviation 0.2 > 0.0058 + 0.1 */
    {
        mc_move_sample s;
        x -= 6.0 * TICK;
        s = sample(60 * TICK, x, 0, 0, 0);
        mc_move_update(&st, &c, &s, &r);
        CHECK(r.reasons & MC_REASON_ACCEL);
    }
}

static void test_vertical_speed(void)
{
    mc_move_config c;
    mc_move_state st;
    mc_result r;
    int i, flagged = 0;
    mc_move_config_default(&c);
    mc_move_init(&st, &c);
    for (i = 0; i < 120; i++) { /* rising at 15 u/s, limit 10 */
        mc_move_sample s = sample(i * TICK, 0, 0, 15.0 * i * TICK, 0);
        mc_move_update(&st, &c, &s, &r);
        if (r.verdict == MC_VERDICT_VIOLATION) flagged = 1;
    }
    CHECK(flagged);
    CHECK(st.reasons_seen & MC_REASON_VERTICAL);
}

/* Flat world at z = 0 with a wall at x in [10, 11]. */
static int g_hook_calls = 0;
static double flat_ground(void *user, const double pos[3])
{
    (void)user;
    g_hook_calls++;
    return pos[2];
}
static int wall_blocks(void *user, const double from[3], const double to[3])
{
    (void)user;
    return (from[0] < 10.0 && to[0] > 11.0) || (from[0] > 11.0 && to[0] < 10.0);
}

static void test_hover_hook(void)
{
    mc_move_config c;
    mc_move_state st;
    mc_result r;
    int i, flagged = 0;
    mc_move_config_default(&c);
    c.hooks.ground_distance = flat_ground;
    mc_move_init(&st, &c);
    /* Honest jump: v0 = 5, g = 9.81, lands after ~1.02 s */
    for (i = 0; i < 180; i++) {
        double t = i * TICK, z = 5.0 * t - 0.5 * 9.81 * t * t;
        mc_move_sample s = sample(t, 0, 0, z > 0.0 ? z : 0.0, 0);
        mc_move_update(&st, &c, &s, &r);
        CHECK(r.verdict == MC_VERDICT_OK);
    }
    /* Rise to 1.5 and hover there for 3 s */
    mc_move_init(&st, &c);
    for (i = 0; i < 240; i++) {
        double t = i * TICK, z = t < 0.5 ? 3.0 * t : 1.5;
        mc_move_sample s = sample(t, 0, 0, z, 0);
        mc_move_update(&st, &c, &s, &r);
        if (r.verdict == MC_VERDICT_VIOLATION) flagged = 1;
    }
    CHECK(flagged);
    CHECK(st.reasons_seen & MC_REASON_HOVER);
    CHECK(!(st.reasons_seen & MC_REASON_VERTICAL));
}

static void test_jump_height_hook(void)
{
    mc_move_config c;
    mc_move_state st;
    mc_result r;
    int i;
    mc_move_config_default(&c);
    c.hooks.ground_distance = flat_ground;
    mc_move_init(&st, &c);
    /* climb steadily to 6 units in 1 s (rise speed OK, jump height not) */
    for (i = 0; i <= 60; i++) {
        mc_move_sample s = sample(i * TICK, 0, 0, 6.0 * i * TICK, 0);
        mc_move_update(&st, &c, &s, &r);
    }
    CHECK(st.reasons_seen & MC_REASON_VERTICAL);
    CHECK(r.verdict == MC_VERDICT_VIOLATION);
    /* counted once per airtime: the tracked overshoot is the final one */
    CHECK(st.rise_excess > 3.8 && st.rise_excess < 3.95);
}

static void test_flight_state_skips_air_checks(void)
{
    mc_move_config c;
    mc_move_state st;
    mc_result r;
    int i;
    three_state_config(&c);
    c.hooks.ground_distance = flat_ground;
    mc_move_init(&st, &c);
    for (i = 0; i < 600; i++) {
        double t = i * TICK;
        mc_move_sample s = sample(t, 0, 0, t < 1.0 ? 5.0 * t : 5.0, VEHICLE);
        mc_move_update(&st, &c, &s, &r);
        CHECK(r.verdict == MC_VERDICT_OK);
    }
}

static void test_collision_hook(void)
{
    mc_move_config c;
    mc_move_state st;
    mc_result r;
    mc_move_sample s;
    mc_move_config_default(&c);
    c.hooks.segment_blocked = wall_blocks;
    c.budget = 1.0;
    mc_move_init(&st, &c);
    s = sample(0.0, 9.5, 0, 0, 0);
    mc_move_update(&st, &c, &s, &r);
    s = sample(0.4, 11.5, 0, 0, 0); /* 2 units in 0.4 s: speed fine */
    mc_move_update(&st, &c, &s, &r);
    CHECK(r.reasons & MC_REASON_COLLISION);
    CHECK(!(r.reasons & MC_REASON_SPEED));
    CHECK(r.verdict == MC_VERDICT_VIOLATION);
}

static void test_hooks_called(void)
{
    mc_move_config c;
    mc_move_state st;
    mc_move_sample s;
    mc_move_config_default(&c);
    c.hooks.ground_distance = flat_ground;
    g_hook_calls = 0;
    mc_move_init(&st, &c);
    s = sample(0.0, 0, 0, 0, 0);
    mc_move_update(&st, &c, &s, NULL);
    s = sample(TICK, 0.05, 0, 0, 0);
    mc_move_update(&st, &c, &s, NULL);
    CHECK(g_hook_calls == 1);
}

static void test_y_up_axis(void)
{
    mc_move_config c;
    mc_move_state st;
    mc_result r;
    int i;
    mc_move_config_default(&c);
    c.up_axis = 1;
    c.states[0].max_rise_speed = 1.0;
    mc_move_init(&st, &c);
    for (i = 0; i < 120; i++) { /* walk at 5 u/s in x/z plane: fine */
        mc_move_sample s = sample(i * TICK, 3.0 * i * TICK, 0, 4.0 * i * TICK, 0);
        mc_move_update(&st, &c, &s, &r);
        CHECK(r.verdict == MC_VERDICT_OK);
    }
}

static void test_invalid_and_stale(void)
{
    mc_move_config c;
    mc_move_state st, before;
    mc_result r;
    mc_move_sample s;
    mc_move_config_default(&c);
    mc_move_init(&st, &c);
    s = sample(1.0, 0, 0, 0, 0);
    mc_move_update(&st, &c, &s, &r);
    s = sample(1.1, 0.5, 0, 0, 0);
    mc_move_update(&st, &c, &s, &r);
    memcpy(&before, &st, sizeof st);

    s = sample(1.2, NAN, 0, 0, 0);
    mc_move_update(&st, &c, &s, &r);
    CHECK(r.reasons == MC_REASON_INVALID_INPUT && r.verdict == MC_VERDICT_SUSPECT);
    s = sample(1.2, 0, INFINITY, 0, 0);
    mc_move_update(&st, &c, &s, &r);
    CHECK(r.reasons == MC_REASON_INVALID_INPUT);
    s = sample(1.2, 0, 0, 1e30, 0);
    mc_move_update(&st, &c, &s, &r);
    CHECK(r.reasons == MC_REASON_INVALID_INPUT);
    s = sample(1.2, 0, 0, 0, 99);
    mc_move_update(&st, &c, &s, &r);
    CHECK(r.reasons == MC_REASON_INVALID_INPUT);
    s = sample(1.2, 0, 0, 0, 0);
    s.extra_allowance = -1.0;
    mc_move_update(&st, &c, &s, &r);
    CHECK(r.reasons == MC_REASON_INVALID_INPUT);
    s = sample(1.2, 0, 0, 0, 0);
    s.server_time = 0.0;
    mc_move_update(&st, &c, &s, &r);
    CHECK(r.reasons == MC_REASON_INVALID_INPUT);
    CHECK(mc_move_update(&st, &c, NULL, &r) == MC_VERDICT_SUSPECT);
    CHECK(st.invalid == 7);
    CHECK(memcmp(st.last_pos, before.last_pos, sizeof st.last_pos) == 0);
    CHECK(st.last_client == before.last_client);

    s = sample(1.05, 0.2, 0, 0, 0); /* reordered: older client time, arrives later */
    s.server_time = 1.2;
    mc_move_update(&st, &c, &s, &r);
    CHECK(r.reasons == MC_REASON_STALE);
    CHECK(st.last_pos[0] == 0.5);

    s = sample(1.1, 0.5, 0, 0, 0); /* duplicate */
    s.server_time = 1.2;
    mc_move_update(&st, &c, &s, &r);
    CHECK(r.verdict == MC_VERDICT_OK);
}

/* Property: random honest movement (bounded speed and acceleration, state
   changes known to the server, float32-quantized positions, loss,
   reordering) never produces a violation. */
static void test_property_honest_movement(void)
{
    mc_move_config c;
    int seed;
    three_state_config(&c);
    c.hooks.ground_distance = flat_ground;
    c.states[WALK].max_accel = 40.0;
    c.states[SPRINT].max_accel = 40.0;
    for (seed = 1; seed <= 200; seed++) {
        mc_prng rng;
        mc_move_state st;
        double pos[3] = {0, 0, 0}, vel[3] = {0, 0, 0}, target[2] = {0, 0};
        double next_change = 0.0, held_t = -1.0, held[3] = {0, 0, 0};
        double last_arrival = 0.0;
        uint32_t state = WALK;
        int i, violations = 0;
        mc_prng_seed(&rng, (uint64_t)seed * 7919u);
        mc_move_init(&st, &c);
        pos[0] = mc_prng_range(&rng, -1000.0, 1000.0);
        pos[1] = mc_prng_range(&rng, -1000.0, 1000.0);
        for (i = 0; i < 3600; i++) {
            const double t = i * TICK;
            double dvx, dvy, dv, maxdv = 30.0 * TICK;
            mc_move_sample s;
            mc_result r;
            if (t >= next_change) {
                double sp, ang = mc_prng_range(&rng, 0.0, 6.283185307179586);
                state = mc_prng_unit(&rng) < 0.4 ? SPRINT : WALK;
                sp = mc_prng_range(&rng, 0.0, c.states[state].max_speed);
                target[0] = sp * cos(ang);
                target[1] = sp * sin(ang);
                next_change = t + mc_prng_range(&rng, 0.3, 4.0);
                if (pos[2] <= 0.0 && mc_prng_unit(&rng) < 0.3) vel[2] = 5.0; /* jump */
            }
            /* when slowing from sprint to walk, keep SPRINT until slow */
            {
                double cur = sqrt(vel[0] * vel[0] + vel[1] * vel[1]);
                if (cur > c.states[WALK].max_speed) state = SPRINT;
            }
            dvx = target[0] - vel[0];
            dvy = target[1] - vel[1];
            dv = sqrt(dvx * dvx + dvy * dvy);
            if (dv > maxdv) {
                dvx *= maxdv / dv;
                dvy *= maxdv / dv;
            }
            vel[0] += dvx;
            vel[1] += dvy;
            if (pos[2] > 0.0 || vel[2] > 0.0) vel[2] -= 9.81 * TICK;
            pos[0] += vel[0] * TICK;
            pos[1] += vel[1] * TICK;
            pos[2] += vel[2] * TICK;
            if (pos[2] < 0.0) {
                pos[2] = 0.0;
                vel[2] = 0.0;
            }
            if (mc_prng_unit(&rng) < 0.1) continue; /* loss */
            s = sample(t, (float)pos[0], (float)pos[1], (float)pos[2], state);
            /* FIFO delivery with jitter: arrival times are monotonic */
            s.server_time = 50.0 + t + mc_prng_range(&rng, 0.02, 0.2);
            if (s.server_time < last_arrival) s.server_time = last_arrival;
            last_arrival = s.server_time;
            if (held_t < 0.0 && mc_prng_unit(&rng) < 0.02) {
                /* hold this one back: it arrives after the next packet */
                held_t = t;
                memcpy(held, s.pos, sizeof held);
                continue;
            }
            mc_move_update(&st, &c, &s, &r);
            if (r.verdict == MC_VERDICT_VIOLATION) violations++;
            if (held_t >= 0.0) {
                mc_move_sample h = sample(held_t, held[0], held[1], held[2], state);
                h.server_time = s.server_time;
                mc_move_update(&st, &c, &h, &r);
                CHECK(r.reasons == MC_REASON_STALE);
                held_t = -1.0;
            }
        }
        CHECK(violations == 0);
        CHECK(st.reasons_seen == 0 || st.reasons_seen == MC_REASON_STALE);
    }
}

int main(void)
{
    RUN(test_config_validate);
    RUN(test_walk_at_limit_ok);
    RUN(test_speed_cheat_detect_time);
    RUN(test_teleport_immediate);
    RUN(test_teleport_ok_flag_and_set_position);
    RUN(test_extra_allowance);
    RUN(test_state_grace);
    RUN(test_forged_dt_is_clamped);
    RUN(test_acceleration);
    RUN(test_vertical_speed);
    RUN(test_hover_hook);
    RUN(test_jump_height_hook);
    RUN(test_flight_state_skips_air_checks);
    RUN(test_collision_hook);
    RUN(test_hooks_called);
    RUN(test_y_up_axis);
    RUN(test_invalid_and_stale);
    RUN(test_property_honest_movement);
    TEST_MAIN_END();
}
