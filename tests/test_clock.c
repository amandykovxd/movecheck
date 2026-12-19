/* SPDX-License-Identifier: MIT */
#include "movecheck/movecheck.h"
#include "mc_test.h"
#include "mc_prng.h"

#include <string.h>

#define TICK (1.0 / 60.0)
#define MAXP 20000

typedef struct pkt {
    double client;
    double server;
} pkt;

static int by_server(const void *a, const void *b)
{
    const pkt *x = (const pkt *)a, *y = (const pkt *)b;
    if (x->server < y->server) return -1;
    if (x->server > y->server) return 1;
    return 0;
}

static pkt g_pkts[MAXP];

/* Feeds packets in arrival order. Returns first server time with a
   VIOLATION, or -1. Also reports the max score seen. */
static double feed(const mc_clock_config *cfg, pkt *p, int n, double *max_score)
{
    mc_clock_state st;
    double first = -1.0;
    int i;
    qsort(p, (size_t)n, sizeof *p, by_server);
    mc_clock_init(&st, cfg);
    if (max_score) *max_score = 0.0;
    for (i = 0; i < n; i++) {
        mc_result r;
        mc_clock_update(&st, cfg, p[i].client, p[i].server, &r);
        if (max_score && r.score > *max_score) *max_score = r.score;
        if (r.verdict == MC_VERDICT_VIOLATION && first < 0.0) first = p[i].server;
    }
    return first;
}

static void test_defaults_validate(void)
{
    mc_clock_config c;
    mc_clock_config_default(&c);
    CHECK(mc_clock_config_validate(&c) == 0);
    CHECK(mc_clock_config_validate(NULL) == -1);
    c.credit_cap = 0.0;
    CHECK(mc_clock_config_validate(&c) == -1);
    mc_clock_config_default(&c);
    c.drift_tolerance = NAN;
    CHECK(mc_clock_config_validate(&c) == -1);
    mc_clock_config_default(&c);
    c.rate_smoothing = 1.5;
    CHECK(mc_clock_config_validate(&c) == -1);
    mc_clock_config_default(&c);
    c.max_time = INFINITY;
    CHECK(mc_clock_config_validate(&c) == -1);
}

static void test_honest_constant_latency(void)
{
    mc_clock_config c;
    int i, n = 0;
    double ms;
    mc_clock_config_default(&c);
    for (i = 0; i < 3600; i++) {
        g_pkts[n].client = 1000.0 + i * TICK;
        g_pkts[n].server = 5.0 + i * TICK + 0.080;
        n++;
    }
    CHECK(feed(&c, g_pkts, n, &ms) < 0.0);
    CHECK(ms < 1e-9);
}

static void test_speedhack_2x_detect_time(void)
{
    mc_clock_config c;
    int i, n = 0;
    double t, expected;
    mc_clock_config_default(&c);
    for (i = 0; i < 600; i++) {
        double real = i * TICK;
        g_pkts[n].client = 2.0 * real;
        g_pkts[n].server = real + 0.05;
        n++;
    }
    t = feed(&c, g_pkts, n, NULL) - 0.05;
    expected = c.credit_cap / (2.0 - 1.0 - c.drift_tolerance);
    CHECK(t > 0.0);
    CHECK(fabs(t - expected) <= 2.0 * TICK);
}

static void test_speedhack_1_1x_detect_time(void)
{
    mc_clock_config c;
    int i, n = 0;
    double t, expected;
    mc_clock_config_default(&c);
    for (i = 0; i < 1200; i++) {
        double real = i * TICK;
        g_pkts[n].client = 1.1 * real;
        g_pkts[n].server = real + 0.05;
        n++;
    }
    t = feed(&c, g_pkts, n, NULL) - 0.05;
    expected = c.credit_cap / (1.1 - 1.0 - c.drift_tolerance);
    CHECK(t > 0.0);
    CHECK(fabs(t - expected) <= 2.0 * TICK);
}

static void test_within_drift_tolerance_never_flags(void)
{
    mc_clock_config c;
    int i, n = 0;
    double ms;
    mc_clock_config_default(&c);
    for (i = 0; i < 18000; i++) { /* 5 minutes */
        double real = i * TICK;
        g_pkts[n].client = (1.0 + 0.0099) * real;
        g_pkts[n].server = real + 0.05;
        n++;
    }
    CHECK(feed(&c, g_pkts, n, &ms) < 0.0);
    CHECK(ms < 1e-6);
}

/* Property: delay spread below credit_cap, clock drift below
   drift_tolerance, loss, duplication and reordering never produce a
   violation, and the score never exceeds spread / cap. */
static void test_property_honest_jitter(void)
{
    mc_clock_config c;
    int seed;
    mc_clock_config_default(&c);
    for (seed = 1; seed <= 300; seed++) {
        mc_prng r;
        int i, n = 0;
        double spread, dmin, drift, loss, ms, offset;
        mc_prng_seed(&r, (uint64_t)seed);
        spread = mc_prng_range(&r, 0.0, 0.95 * c.credit_cap);
        dmin = mc_prng_range(&r, 0.0, 0.3);
        drift = mc_prng_range(&r, -0.009, 0.009);
        loss = mc_prng_range(&r, 0.0, 0.3);
        offset = mc_prng_range(&r, -1e5, 1e5);
        for (i = 0; i < 3000 && n < MAXP - 2; i++) {
            double real = i * TICK;
            pkt p;
            if (mc_prng_unit(&r) < loss) continue;
            p.client = offset + real * (1.0 + drift);
            p.server = 100.0 + real + dmin + spread * mc_prng_unit(&r);
            g_pkts[n++] = p;
            if (mc_prng_unit(&r) < 0.02) { /* duplicate with its own delay */
                p.server = 100.0 + real + dmin + spread * mc_prng_unit(&r);
                g_pkts[n++] = p;
            }
        }
        CHECK(feed(&c, g_pkts, n, &ms) < 0.0);
        CHECK(ms <= spread / c.credit_cap + 1e-6);
    }
}

/* A lag spike holds packets and releases them in a burst. */
static int build_spike(double spike_start, double spike_len, double base)
{
    int i, n = 0;
    for (i = 0; i < 1800; i++) {
        double real = i * TICK;
        double arrive = real + base;
        if (real >= spike_start && real < spike_start + spike_len)
            arrive = spike_start + spike_len + base;
        g_pkts[n].client = real;
        g_pkts[n].server = arrive;
        n++;
    }
    return n;
}

static void test_lag_spike_below_cap_ok(void)
{
    mc_clock_config c;
    int n;
    mc_clock_config_default(&c);
    n = build_spike(10.0, 0.45, 0.04);
    CHECK(feed(&c, g_pkts, n, NULL) < 0.0);
}

static void test_lag_spike_above_cap_flags(void)
{
    /* Documented limitation: a spike longer than credit_cap is
       indistinguishable from a burst of forged time. */
    mc_clock_config c;
    int n;
    mc_clock_config_default(&c);
    n = build_spike(10.0, 0.8, 0.04);
    CHECK(feed(&c, g_pkts, n, NULL) > 0.0);
    c.credit_cap = 1.0;
    n = build_spike(10.0, 0.8, 0.04);
    CHECK(feed(&c, g_pkts, n, NULL) < 0.0);
}

static void test_slow_clock_not_flagged_rate_reported(void)
{
    mc_clock_config c;
    mc_clock_state st;
    int i;
    mc_clock_config_default(&c);
    mc_clock_init(&st, &c);
    for (i = 0; i < 1200; i++) {
        mc_result r;
        mc_clock_update(&st, &c, 0.5 * i * TICK, i * TICK, &r);
        CHECK(r.verdict == MC_VERDICT_OK);
    }
    CHECK(st.has_rate);
    CHECK_NEAR(st.rate, 0.5, 0.01);
}

static void test_rate_estimate_speedhack(void)
{
    mc_clock_config c;
    mc_clock_state st;
    int i;
    mc_clock_config_default(&c);
    mc_clock_init(&st, &c);
    CHECK(!st.has_rate);
    for (i = 0; i < 1200; i++) mc_clock_update(&st, &c, 1.3 * i * TICK, i * TICK, NULL);
    CHECK(st.has_rate);
    CHECK_NEAR(st.rate, 1.3, 0.01);
    CHECK(st.reasons_seen & MC_REASON_CLOCK_AHEAD);
}

static void test_invalid_inputs(void)
{
    mc_clock_config c;
    mc_clock_state st, before;
    mc_result r;
    mc_clock_config_default(&c);
    mc_clock_init(&st, &c);
    mc_clock_update(&st, &c, 1.0, 1.0, &r);
    CHECK(r.verdict == MC_VERDICT_OK && r.reasons == 0);
    memcpy(&before, &st, sizeof st);

    mc_clock_update(&st, &c, NAN, 2.0, &r);
    CHECK(r.reasons == MC_REASON_INVALID_INPUT);
    CHECK(r.verdict == MC_VERDICT_SUSPECT);
    mc_clock_update(&st, &c, 2.0, INFINITY, &r);
    CHECK(r.reasons == MC_REASON_INVALID_INPUT);
    mc_clock_update(&st, &c, 1e300, 2.0, &r);
    CHECK(r.reasons == MC_REASON_INVALID_INPUT);
    mc_clock_update(&st, &c, -INFINITY, 2.0, &r);
    CHECK(r.reasons == MC_REASON_INVALID_INPUT);
    mc_clock_update(&st, &c, 2.0, 0.5, &r); /* server time backwards */
    CHECK(r.reasons == MC_REASON_INVALID_INPUT);
    CHECK(st.invalid == 5);
    CHECK(st.credit == before.credit);
    CHECK(st.last_client == before.last_client);
    CHECK(st.last_server == before.last_server);

    CHECK(mc_clock_update(NULL, &c, 1.0, 1.0, &r) == MC_VERDICT_SUSPECT);
    CHECK(mc_clock_update(&st, NULL, 1.0, 1.0, NULL) == MC_VERDICT_SUSPECT);
}

static void test_reorder_and_duplicates(void)
{
    mc_clock_config c;
    mc_clock_state st;
    mc_result r;
    mc_clock_config_default(&c);
    mc_clock_init(&st, &c);
    mc_clock_update(&st, &c, 0.0, 0.0, &r);
    mc_clock_update(&st, &c, 0.2, 0.2, &r);
    mc_clock_update(&st, &c, 0.1, 0.21, &r); /* older packet arrives late */
    CHECK(r.reasons & MC_REASON_STALE);
    CHECK(r.verdict == MC_VERDICT_OK);
    mc_clock_update(&st, &c, 0.1, 0.21, &r); /* exact duplicate */
    CHECK(r.reasons & MC_REASON_STALE);
    CHECK(st.stale == 2);
    CHECK(st.last_client == 0.2);
}

static void test_forward_jump_is_violation_and_bounded(void)
{
    mc_clock_config c;
    mc_clock_state st;
    mc_result r;
    mc_clock_config_default(&c);
    mc_clock_init(&st, &c);
    mc_clock_update(&st, &c, 0.0, 0.0, &r);
    mc_clock_update(&st, &c, 100.0, 0.016, &r);
    CHECK(r.verdict == MC_VERDICT_VIOLATION);
    CHECK(r.reasons & MC_REASON_CLOCK_AHEAD);
    CHECK(r.score == 1.0);
    CHECK(st.credit == -c.credit_cap);
}

static void test_credit_never_exceeds_cap_after_idle(void)
{
    /* Idle for an hour, then burst more than cap of client time. */
    mc_clock_config c;
    mc_clock_state st;
    mc_result r;
    int i;
    mc_clock_config_default(&c);
    mc_clock_init(&st, &c);
    mc_clock_update(&st, &c, 0.0, 0.0, &r);
    mc_clock_update(&st, &c, 0.0, 3600.0, &r);
    CHECK(st.credit == c.credit_cap);
    for (i = 1; i <= 60; i++) mc_clock_update(&st, &c, i * TICK, 3600.0, &r);
    CHECK(r.verdict == MC_VERDICT_VIOLATION);
}

/* 2x speedhack for 3 s: flagged after ~0.5 s, and by the end the bucket
   is at its floor of -credit_cap. Returns the last real time fed. */
static double drive_to_violation(mc_clock_state *st, const mc_clock_config *c)
{
    int i;
    double real = 0.0;
    mc_clock_init(st, c);
    for (i = 0; i < 180; i++) {
        real = i * TICK;
        mc_clock_update(st, c, 2.0 * real, real, NULL);
    }
    return mc_clock_score(st, c) >= 1.0 ? real : -1.0;
}

static void test_resync_recovers_immediately(void)
{
    mc_clock_config c;
    mc_clock_state st;
    mc_result r;
    double t0;
    uint64_t packets, stale;
    int i, bad = 0;
    mc_clock_config_default(&c);
    t0 = drive_to_violation(&st, &c);
    CHECK(t0 > 0.0);
    CHECK(st.credit == -c.credit_cap);
    packets = st.packets;
    stale = st.stale;

    /* Server rewinds the client to real time; first packet after that. */
    CHECK(mc_clock_resync(&st, &c, t0 + TICK, t0 + TICK + 0.05) == 0);
    CHECK(st.credit == c.credit_cap);
    CHECK(mc_clock_score(&st, &c) == 0.0);
    CHECK(st.resyncs == 1);
    CHECK(st.packets == packets && st.stale == stale);
    CHECK(st.reasons_seen & MC_REASON_CLOCK_AHEAD);

    for (i = 2; i < 600; i++) {
        double real = t0 + i * TICK;
        mc_clock_update(&st, &c, real, real + 0.05, &r);
        if (r.verdict != MC_VERDICT_OK) bad++;
    }
    CHECK(bad == 0);
}

static void test_without_resync_recovery_is_slow(void)
{
    /* Documents why resync exists: from -cap, an honest clock regains
       drift_tolerance s of credit per second. */
    mc_clock_config c;
    mc_clock_state st;
    mc_result r;
    double t0, recovered = -1.0;
    int i;
    mc_clock_config_default(&c);
    t0 = drive_to_violation(&st, &c);
    CHECK(t0 > 0.0);
    for (i = 1; i < 60 * 120; i++) {
        double real = t0 + i * TICK;
        /* client resumes at an honest rate from where it left off */
        mc_clock_update(&st, &c, 2.0 * t0 + i * TICK, real, &r);
        if (r.verdict == MC_VERDICT_OK) {
            recovered = i * TICK;
            break;
        }
    }
    /* score < suspect_score needs credit > cap/2, i.e. 1.5 * cap of credit */
    CHECK_NEAR(recovered, 1.5 * c.credit_cap / c.drift_tolerance, 2.0 * TICK);
}

static void test_resync_still_detects_speedhack(void)
{
    mc_clock_config c;
    mc_clock_state st;
    mc_result r;
    double t0, first = -1.0, expected;
    int i;
    mc_clock_config_default(&c);
    t0 = drive_to_violation(&st, &c);
    CHECK(mc_clock_resync(&st, &c, t0, t0) == 0);
    for (i = 1; i < 600 && first < 0.0; i++) {
        double real = i * TICK;
        mc_clock_update(&st, &c, t0 + 2.0 * real, t0 + real, &r);
        if (r.verdict == MC_VERDICT_VIOLATION) first = real;
    }
    expected = c.credit_cap / (2.0 - 1.0 - c.drift_tolerance);
    CHECK(fabs(first - expected) <= 2.0 * TICK);
}

static void test_resync_invalid_and_uninitialized(void)
{
    mc_clock_config c;
    mc_clock_state st, before;
    mc_clock_config_default(&c);
    mc_clock_init(&st, &c);

    CHECK(mc_clock_resync(NULL, &c, 0.0, 0.0) == -1);
    CHECK(mc_clock_resync(&st, NULL, 0.0, 0.0) == -1);
    CHECK(mc_clock_resync(&st, &c, NAN, 0.0) == -1);
    CHECK(mc_clock_resync(&st, &c, 0.0, INFINITY) == -1);
    CHECK(mc_clock_resync(&st, &c, 2e9, 0.0) == -1);
    CHECK(st.invalid == 4);
    CHECK(!st.initialized && st.resyncs == 0);

    /* Resync on a fresh state initializes it. */
    CHECK(mc_clock_resync(&st, &c, 50.0, 10.0) == 0);
    CHECK(st.initialized && st.credit == c.credit_cap);
    CHECK(st.last_client == 50.0 && st.last_server == 10.0);

    /* Client time may go backwards; server time may not. */
    CHECK(mc_clock_resync(&st, &c, 40.0, 11.0) == 0);
    CHECK(st.last_client == 40.0);
    memcpy(&before, &st, sizeof st);
    CHECK(mc_clock_resync(&st, &c, 41.0, 10.5) == -1);
    CHECK(st.invalid == before.invalid + 1);
    CHECK(st.credit == before.credit && st.last_client == before.last_client &&
          st.last_server == before.last_server && st.resyncs == before.resyncs);
}

static void test_names(void)
{
    CHECK(strcmp(mc_reason_name(MC_REASON_TELEPORT), "teleport") == 0);
    CHECK(strcmp(mc_reason_name(0), "unknown") == 0);
    CHECK(strcmp(mc_reason_name(MC_REASON_SPEED | MC_REASON_RATE), "unknown") == 0);
    CHECK(strcmp(mc_verdict_name(MC_VERDICT_VIOLATION), "violation") == 0);
    CHECK(strcmp(mc_verdict_name((mc_verdict)7), "unknown") == 0);
    CHECK(strcmp(mc_version(), MOVECHECK_VERSION_STRING) == 0);
}

int main(void)
{
    RUN(test_defaults_validate);
    RUN(test_honest_constant_latency);
    RUN(test_speedhack_2x_detect_time);
    RUN(test_speedhack_1_1x_detect_time);
    RUN(test_within_drift_tolerance_never_flags);
    RUN(test_property_honest_jitter);
    RUN(test_lag_spike_below_cap_ok);
    RUN(test_lag_spike_above_cap_flags);
    RUN(test_slow_clock_not_flagged_rate_reported);
    RUN(test_rate_estimate_speedhack);
    RUN(test_invalid_inputs);
    RUN(test_reorder_and_duplicates);
    RUN(test_forward_jump_is_violation_and_bounded);
    RUN(test_credit_never_exceeds_cap_after_idle);
    RUN(test_resync_recovers_immediately);
    RUN(test_without_resync_recovery_is_slow);
    RUN(test_resync_still_detects_speedhack);
    RUN(test_resync_invalid_and_uninitialized);
    RUN(test_names);
    TEST_MAIN_END();
}
