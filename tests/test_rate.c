/* SPDX-License-Identifier: MIT */
#include "movecheck/movecheck.h"
#include "mc_test.h"
#include "mc_prng.h"

#include <string.h>

static void test_config_validate(void)
{
    mc_rate_config c;
    mc_rate_config_default(&c);
    CHECK(mc_rate_config_validate(&c) == 0);
    CHECK(mc_rate_config_validate(NULL) == -1);
    c.min_interval = 0.0;
    CHECK(mc_rate_config_validate(&c) == -1);
    mc_rate_config_default(&c);
    c.tolerance = -0.1;
    CHECK(mc_rate_config_validate(&c) == -1);
    mc_rate_config_default(&c);
    c.budget = INFINITY;
    CHECK(mc_rate_config_validate(&c) == -1);
}

/* Fire `n` actions every `interval` seconds starting at t0. Returns the
   time of the first violation (relative to t0) or -1. */
static double fire(const mc_rate_config *c, mc_rate_state *st, double t0, double interval,
                   int n, uint64_t *rejected)
{
    double first = -1.0;
    int i;
    uint64_t before = st->rejected;
    for (i = 0; i < n; i++) {
        mc_result r;
        mc_rate_update(st, c, t0 + i * interval, &r);
        if (r.verdict == MC_VERDICT_VIOLATION && first < 0.0) first = i * interval;
    }
    if (rejected) *rejected = st->rejected - before;
    return first;
}

static void test_exact_cadence_ok(void)
{
    mc_rate_config c;
    mc_rate_state st;
    uint64_t rej;
    mc_rate_config_default(&c);
    mc_rate_init(&st, &c);
    CHECK(fire(&c, &st, 1000.0, 0.1, 5000, &rej) < 0.0);
    CHECK(rej == 0);
}

static void test_frame_aligned_client_fire(void)
{
    /* 600 RPM at 60 fps: the client fires on the first frame where the
       weapon is ready; frame times accumulate rounding error. */
    mc_rate_config c;
    mc_rate_state st;
    double frame = 0.0, ready = 0.0;
    int i;
    mc_rate_config_default(&c);
    mc_rate_init(&st, &c);
    for (i = 0; i < 60 * 600; i++) {
        frame += 1.0 / 60.0;
        if (frame >= ready) {
            mc_result r;
            mc_rate_update(&st, &c, frame, &r);
            CHECK(r.reasons == 0);
            ready = frame + 0.1;
        }
    }
    CHECK(st.rejected == 0);
}

static void test_rapid_fire_1_5x(void)
{
    mc_rate_config c;
    mc_rate_state st;
    uint64_t rej;
    double t;
    mc_rate_config_default(&c);
    mc_rate_init(&st, &c);
    t = fire(&c, &st, 0.0, 0.1 / 1.5, 300, &rej);
    CHECK(t > 0.0 && t < 1.0);
    /* A rejected action does not advance the schedule, and the next
       accepted one restarts it from its own time, so every other shot is
       rejected and the accepted cadence (0.133 s) is slower than legal. */
    CHECK(rej >= 145 && rej <= 155);
}

static void test_rapid_fire_1_05x_eventually(void)
{
    mc_rate_config c;
    mc_rate_state st;
    double t;
    mc_rate_config_default(&c);
    mc_rate_init(&st, &c);
    t = fire(&c, &st, 0.0, 0.1 / 1.05, 600, NULL);
    CHECK(t > 1.0 && t < 5.0); /* measured: 2.19 s */
}

static void test_rejects_do_not_advance_schedule(void)
{
    mc_rate_config c;
    mc_rate_state st;
    mc_result r;
    mc_rate_config_default(&c);
    mc_rate_init(&st, &c);
    mc_rate_update(&st, &c, 0.0, &r);
    mc_rate_update(&st, &c, 0.01, &r);
    CHECK(r.reasons == MC_REASON_RATE);
    CHECK(r.reasons & MC_RATE_REJECT_MASK);
    mc_rate_update(&st, &c, 0.1, &r);
    CHECK(r.reasons == 0);
}

static void test_debt_recovers(void)
{
    mc_rate_config c;
    mc_rate_state st;
    mc_result r;
    mc_rate_config_default(&c);
    mc_rate_init(&st, &c);
    mc_rate_update(&st, &c, 0.0, &r);
    mc_rate_update(&st, &c, 0.01, &r);
    mc_rate_update(&st, &c, 0.02, &r);
    CHECK_NEAR(st.debt, 2.0 - 0.2 * 0.01, 1e-12);
    CHECK(r.verdict == MC_VERDICT_SUSPECT);
    mc_rate_update(&st, &c, 20.0, &r);
    CHECK(st.debt == 0.0);
    CHECK(r.verdict == MC_VERDICT_OK && r.score == 0.0);
}

/* Property (GCRA / CDV tolerance): actions sent no faster than
   min_interval and delivered FIFO with delay spread <= tolerance always
   conform when timed by server receive time. */
static void test_property_server_time_jitter(void)
{
    mc_rate_config c;
    int seed;
    mc_rate_config_default(&c);
    for (seed = 1; seed <= 300; seed++) {
        mc_prng rng;
        mc_rate_state st;
        double send = 0.0, last_arrival = 0.0, dmin, spread;
        int i;
        mc_prng_seed(&rng, (uint64_t)seed);
        c.min_interval = mc_prng_range(&rng, 0.03, 1.0);
        c.tolerance = mc_prng_range(&rng, 0.0, 0.3);
        spread = c.tolerance * mc_prng_unit(&rng);
        dmin = mc_prng_range(&rng, 0.0, 0.2);
        mc_rate_init(&st, &c);
        for (i = 0; i < 2000; i++) {
            mc_result r;
            double arrival;
            send += c.min_interval;
            if (mc_prng_unit(&rng) < 0.3) send += mc_prng_range(&rng, 0.0, 2.0); /* pause */
            arrival = send + dmin + spread * mc_prng_unit(&rng);
            if (arrival < last_arrival) arrival = last_arrival;
            last_arrival = arrival;
            mc_rate_update(&st, &c, arrival, &r);
            CHECK(r.reasons == 0);
        }
    }
}

static void test_stale_and_invalid(void)
{
    mc_rate_config c;
    mc_rate_state st;
    mc_result r;
    mc_rate_config_default(&c);
    mc_rate_init(&st, &c);
    mc_rate_update(&st, &c, 1.0, &r);
    mc_rate_update(&st, &c, 1.2, &r);
    mc_rate_update(&st, &c, 1.1, &r);
    CHECK(r.reasons == MC_REASON_STALE);
    CHECK(st.debt == 0.0);
    mc_rate_update(&st, &c, NAN, &r);
    CHECK(r.reasons == MC_REASON_INVALID_INPUT && r.verdict == MC_VERDICT_SUSPECT);
    mc_rate_update(&st, &c, -INFINITY, &r);
    CHECK(r.reasons == MC_REASON_INVALID_INPUT);
    mc_rate_update(&st, &c, 1e200, &r);
    CHECK(r.reasons == MC_REASON_INVALID_INPUT);
    CHECK(st.invalid == 3);
    CHECK(st.last_time == 1.2);
    CHECK(mc_rate_update(NULL, &c, 1.0, NULL) == MC_VERDICT_SUSPECT);
}

int main(void)
{
    RUN(test_config_validate);
    RUN(test_exact_cadence_ok);
    RUN(test_frame_aligned_client_fire);
    RUN(test_rapid_fire_1_5x);
    RUN(test_rapid_fire_1_05x_eventually);
    RUN(test_rejects_do_not_advance_schedule);
    RUN(test_debt_recovers);
    RUN(test_property_server_time_jitter);
    RUN(test_stale_and_invalid);
    TEST_MAIN_END();
}
