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
    mc_rate_config_default(&c);
    CHECK(c.reorder_window == 0.0);
    c.reorder_window = 1.0;
    CHECK(mc_rate_config_validate(&c) == 0);
    c.reorder_window = -0.1;
    CHECK(mc_rate_config_validate(&c) == -1);
    c.reorder_window = NAN;
    CHECK(mc_rate_config_validate(&c) == -1);
    c.reorder_window = INFINITY;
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

/* ---------------------------------------------------------------------- */
/* Reorder window                                                         */
/* ---------------------------------------------------------------------- */

static void window_config(mc_rate_config *c, double window)
{
    mc_rate_config_default(c);
    c->reorder_window = window;
}

static int cmp_double(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : (x > y ? 1 : 0);
}

/* Nonzero if the times, sorted, conform to GCRA(min_interval, tolerance).
   This is the guarantee the window has to keep whatever the arrival order.
   Same arithmetic as the library, so the comparison is exact. */
static int conforms(const mc_rate_config *c, double *t, size_t n)
{
    double tat;
    size_t i;
    if (n == 0) return 1;
    qsort(t, n, sizeof *t, cmp_double);
    tat = t[0];
    for (i = 0; i < n; i++) {
        if (t[i] < tat - c->tolerance) return 0;
        tat = (t[i] > tat ? t[i] : tat) + c->min_interval;
    }
    return 1;
}

typedef struct delivery {
    double arrival;
    double stamp;
    int index;
} delivery;

static int by_arrival(const void *a, const void *b)
{
    const delivery *x = (const delivery *)a, *y = (const delivery *)b;
    if (x->arrival != y->arrival) return x->arrival < y->arrival ? -1 : 1;
    return x->index < y->index ? -1 : (x->index > y->index ? 1 : 0);
}

static void test_reorder_accepts_late_action(void)
{
    mc_rate_config c;
    mc_rate_state st;
    mc_result r;
    window_config(&c, 0.5);
    mc_rate_init(&st, &c);
    mc_rate_update(&st, &c, 1.0, &r);
    mc_rate_update(&st, &c, 1.2, &r);
    mc_rate_update(&st, &c, 1.1, &r); /* sent before 1.2, arrived after it */
    CHECK(r.reasons == 0 && r.verdict == MC_VERDICT_OK && r.score == 0.0);
    CHECK(st.reordered == 1 && st.rejected == 0);
    CHECK(st.last_time == 1.2);
    CHECK_NEAR(st.tat, 1.3, 1e-12); /* 1.1 counts: the next action is due at 1.3 */
    mc_rate_update(&st, &c, 1.3, &r);
    CHECK(r.reasons == 0);
    mc_rate_update(&st, &c, 1.35, &r);
    CHECK(r.reasons == MC_REASON_RATE);

    /* Without the window the late action is stale, as before. */
    mc_rate_config_default(&c);
    mc_rate_init(&st, &c);
    mc_rate_update(&st, &c, 1.0, &r);
    mc_rate_update(&st, &c, 1.2, &r);
    mc_rate_update(&st, &c, 1.1, &r);
    CHECK(r.reasons == MC_REASON_STALE && st.reordered == 0);
}

static void test_reorder_before_first_action(void)
{
    /* Until the history forgets anything, a late action may also be older
       than every action seen so far, e.g. the first two shots swapped. */
    mc_rate_config c;
    mc_rate_state st;
    mc_result r;
    window_config(&c, 0.5);
    mc_rate_init(&st, &c);
    mc_rate_update(&st, &c, 1.1, &r);
    mc_rate_update(&st, &c, 1.0, &r);
    CHECK(r.reasons == 0 && st.reordered == 1);
    CHECK_NEAR(st.tat, 1.2, 1e-12);
    mc_rate_update(&st, &c, 1.05, &r);
    CHECK(r.reasons == MC_REASON_RATE);
    mc_rate_update(&st, &c, 0.9, &r);
    CHECK(r.reasons == 0 && st.reordered == 2);
    mc_rate_update(&st, &c, 0.95, &r);
    CHECK(r.reasons == MC_REASON_RATE);
}

static void test_reorder_checks_both_neighbours(void)
{
    mc_rate_config c;
    mc_rate_state st;
    mc_result r;
    window_config(&c, 0.5);
    mc_rate_init(&st, &c);
    mc_rate_update(&st, &c, 1.0, &r);
    mc_rate_update(&st, &c, 1.2, &r);
    mc_rate_update(&st, &c, 1.05, &r); /* too close to 1.0 */
    CHECK(r.reasons == MC_REASON_RATE);
    mc_rate_update(&st, &c, 1.15, &r); /* fine after 1.0, too close to 1.2 */
    CHECK(r.reasons == MC_REASON_RATE);
    CHECK(st.rejected == 2 && st.reordered == 0);
    CHECK_NEAR(st.debt, 2.0, 1e-12); /* charged like any early action */
    CHECK(r.verdict == MC_VERDICT_SUSPECT);
    CHECK_NEAR(st.tat, 1.3, 1e-12); /* schedule unchanged */
    /* 10 ms early for 1.2 is within the tolerance, but the tolerance is not
       granted twice: the next action is now due at 1.31, not 1.3. */
    mc_rate_update(&st, &c, 1.11, &r);
    CHECK(r.reasons == 0);
    CHECK_NEAR(st.tat, 1.31, 1e-12);
}

static void test_reorder_window_limit(void)
{
    mc_rate_config c;
    mc_rate_state st;
    mc_result r;
    int i;
    window_config(&c, 0.55);
    mc_rate_init(&st, &c);
    for (i = 0; i <= 5; i++) mc_rate_update(&st, &c, 0.2 * i, &r); /* 0 .. 1.0 */
    mc_rate_update(&st, &c, 0.3, &r); /* 0.7 s late: beyond the window */
    CHECK(r.reasons == MC_REASON_STALE);
    mc_rate_update(&st, &c, 0.5, &r); /* 0.5 s late: checked, and fits */
    CHECK(r.reasons == 0);
    mc_rate_update(&st, &c, 0.5, &r); /* repeat of a remembered time */
    CHECK(r.reasons == MC_REASON_STALE);
    CHECK(st.debt == 0.0 && st.reordered == 1 && st.rejected == 2);
}

static void test_reorder_history_limit(void)
{
    /* Only the last MC_RATE_HISTORY accepted actions are remembered; an
       action older than all of them can't be checked and stays stale. */
    mc_rate_config c;
    mc_rate_state st;
    mc_result r;
    int i;
    window_config(&c, 100.0);
    mc_rate_init(&st, &c);
    for (i = 0; i <= MC_RATE_HISTORY; i++) mc_rate_update(&st, &c, 0.2 * i, &r);
    CHECK(st.recent_count == MC_RATE_HISTORY && st.rejected == 0);
    mc_rate_update(&st, &c, 0.1, &r); /* the gap after 0.0, which was forgotten */
    CHECK(r.reasons == MC_REASON_STALE);
    mc_rate_update(&st, &c, 0.3, &r); /* the gap after 0.2, still remembered */
    CHECK(r.reasons == 0);
    CHECK(st.recent_count == MC_RATE_HISTORY && st.recent[0] == 0.3);
}

static void test_reorder_full_history_oldest(void)
{
    /* With exactly MC_RATE_HISTORY actions accepted, a late action older
       than all of them is still checked; it is accepted and forgotten at
       once, and from then on the history no longer reaches back that far. */
    mc_rate_config c;
    mc_rate_state st;
    mc_result r;
    int i;
    window_config(&c, 100.0);
    mc_rate_init(&st, &c);
    for (i = 0; i < MC_RATE_HISTORY; i++) mc_rate_update(&st, &c, 1.0 + 0.2 * i, &r);
    CHECK(st.recent_count == MC_RATE_HISTORY && st.rejected == 0);
    mc_rate_update(&st, &c, 0.8, &r);
    CHECK(r.reasons == 0 && st.reordered == 1);
    CHECK(st.recent[0] == 1.0 && st.recent_count == MC_RATE_HISTORY);
    CHECK_NEAR(st.recent_tat, 0.9, 1e-12);
    mc_rate_update(&st, &c, 0.9, &r); /* would fit, but 0.8 is only a summary now */
    CHECK(r.reasons == MC_REASON_STALE);
}

static void test_reorder_duplicates(void)
{
    /* Repeats are handled as before, with or without the window: a repeat
       of an older action is stale, a repeat of the newest one is charged. */
    int w;
    for (w = 0; w < 2; w++) {
        mc_rate_config c;
        mc_rate_state st;
        mc_result r;
        window_config(&c, w ? 0.5 : 0.0);
        mc_rate_init(&st, &c);
        mc_rate_update(&st, &c, 1.0, &r);
        mc_rate_update(&st, &c, 1.1, &r);
        mc_rate_update(&st, &c, 1.2, &r);
        mc_rate_update(&st, &c, 1.1, &r);
        CHECK(r.reasons == MC_REASON_STALE && st.debt == 0.0);
        mc_rate_update(&st, &c, 1.2, &r);
        CHECK(r.reasons == MC_REASON_RATE && st.debt == 1.0);
        mc_rate_update(&st, &c, 1.0, &r);
        CHECK(r.reasons == MC_REASON_STALE && st.debt == 1.0);
        CHECK(st.reordered == 0);
    }
}

static void test_reorder_window_toggled(void)
{
    /* The window may be switched between calls: switching it off forgets
       the history, switching it on starts a new one at the next action. */
    mc_rate_config on, off;
    mc_rate_state st;
    mc_result r;
    window_config(&on, 0.5);
    mc_rate_config_default(&off);
    mc_rate_init(&st, &on);
    mc_rate_update(&st, &on, 0.0, &r);
    mc_rate_update(&st, &on, 0.2, &r);
    CHECK(st.recent_count == 2);
    mc_rate_update(&st, &off, 0.4, &r);
    CHECK(r.reasons == 0 && st.recent_count == 0);
    mc_rate_update(&st, &on, 0.3, &r); /* nothing to check it against */
    CHECK(r.reasons == MC_REASON_STALE);
    mc_rate_update(&st, &on, 0.49, &r); /* 10 ms early; the new history starts here */
    mc_rate_update(&st, &on, 0.8, &r);
    CHECK(r.reasons == 0 && st.recent_count == 2);
    mc_rate_update(&st, &on, 0.575, &r); /* too close after the early 0.49 */
    CHECK(r.reasons == MC_REASON_RATE);
    mc_rate_update(&st, &on, 0.6, &r);
    CHECK(r.reasons == 0 && st.reordered == 1);
    mc_rate_update(&st, &on, 0.45, &r); /* older than the new history */
    CHECK(r.reasons == MC_REASON_STALE);
}

/* Property: actions that arrive in time order (repeats included) get
   bit-identical results with and without the window, honest or not. */
static void test_property_window_in_order_identical(void)
{
    int seed;
    for (seed = 1; seed <= 200; seed++) {
        mc_prng rng;
        mc_rate_config a, b;
        mc_rate_state sa, sb;
        double t;
        int i, same = 1;
        mc_prng_seed(&rng, (uint64_t)seed);
        mc_rate_config_default(&a);
        a.min_interval = mc_prng_range(&rng, 0.03, 1.0);
        a.tolerance = mc_prng_range(&rng, 0.0, 0.5) * a.min_interval;
        a.budget = mc_prng_range(&rng, 1.0, 5.0);
        b = a;
        b.reorder_window = mc_prng_range(&rng, 0.01, 3.0);
        mc_rate_init(&sa, &a);
        mc_rate_init(&sb, &b);
        t = mc_prng_range(&rng, 0.0, 1000.0);
        for (i = 0; i < 3000; i++) {
            mc_result ra, rb;
            const double u = mc_prng_unit(&rng);
            if (u < 0.1)
                t += mc_prng_range(&rng, 0.0, 3.0); /* pause */
            else if (u >= 0.15) /* else: same time again */
                t += a.min_interval * mc_prng_range(&rng, 0.4, 1.3);
            mc_rate_update(&sa, &a, t, &ra);
            mc_rate_update(&sb, &b, t, &rb);
            if (ra.verdict != rb.verdict || ra.reasons != rb.reasons || ra.score != rb.score)
                same = 0;
        }
        CHECK(same);
        CHECK(sa.tat == sb.tat && sa.debt == sb.debt && sa.rejected == sb.rejected);
        CHECK(sa.rejected > 0 && sb.reordered == 0);
    }
}

/* Property: honest actions delivered out of order are all accepted as long
   as each one arrives at most reorder_window late and fewer than
   MC_RATE_HISTORY newer ones overtake it, the first one included. Honest
   means an ideal schedule no faster than min_interval plus timestamp noise
   within the tolerance. */
static void test_property_window_reordered_honest(void)
{
    static delivery d[3000];
    uint64_t reordered = 0;
    int seed;
    for (seed = 1; seed <= 200; seed++) {
        mc_prng rng;
        mc_rate_config c;
        mc_rate_state st;
        double ideal, late;
        int i, n = 3000, ok = 1;
        mc_prng_seed(&rng, (uint64_t)seed);
        mc_rate_config_default(&c);
        c.min_interval = mc_prng_range(&rng, 0.03, 1.0);
        c.tolerance = mc_prng_range(&rng, 0.01, 0.5) * c.min_interval;
        c.reorder_window = mc_prng_range(&rng, 0.05, 3.0);
        /* Longest delay: inside the window, and short enough that at most
           MC_RATE_HISTORY - 2 newer actions (at least min_interval -
           tolerance apart) can arrive first. */
        late = 0.9 * c.reorder_window;
        if (late > (MC_RATE_HISTORY - 3) * (c.min_interval - c.tolerance))
            late = (MC_RATE_HISTORY - 3) * (c.min_interval - c.tolerance);
        ideal = mc_prng_range(&rng, 0.0, 1000.0);
        for (i = 0; i < n; i++) {
            if (i > 0) {
                ideal += c.min_interval;
                if (mc_prng_unit(&rng) < 0.2) ideal += mc_prng_range(&rng, 0.0, 2.0 * c.min_interval);
            }
            d[i].stamp = ideal + 0.9 * c.tolerance * mc_prng_unit(&rng);
            d[i].arrival = d[i].stamp + late * mc_prng_unit(&rng);
            d[i].index = i;
        }
        qsort(d, (size_t)n, sizeof d[0], by_arrival);
        mc_rate_init(&st, &c);
        for (i = 0; i < n; i++) {
            mc_result r;
            mc_rate_update(&st, &c, d[i].stamp, &r);
            if (r.reasons != 0) ok = 0;
        }
        CHECK(ok);
        reordered += st.reordered;
    }
    CHECK(reordered > 100000); /* most of them did arrive out of order */
}

/* Property: whatever the times and the arrival order, the accepted actions
   sorted by time conform to GCRA(min_interval, tolerance), so reordering
   never gets more actions through than the rate allows. */
static void test_property_window_accepted_conform(void)
{
    static delivery d[2000];
    static double acc[2000];
    int seed;
    for (seed = 1; seed <= 300; seed++) {
        mc_prng rng;
        mc_rate_config c;
        mc_rate_state st;
        double t;
        size_t n_acc = 0;
        int i, n = 2000;
        mc_prng_seed(&rng, (uint64_t)seed);
        mc_rate_config_default(&c);
        c.min_interval = mc_prng_range(&rng, 0.03, 1.0);
        /* up to 1.5x the interval: bursts of equal times can conform */
        c.tolerance = mc_prng_range(&rng, 0.0, 1.5) * c.min_interval;
        c.reorder_window = mc_prng_unit(&rng) < 0.1 ? 0.0 : mc_prng_range(&rng, 0.0, 4.0);
        t = mc_prng_range(&rng, 0.0, 1000.0);
        for (i = 0; i < n; i++) {
            const double u = mc_prng_unit(&rng);
            t += c.min_interval * mc_prng_range(&rng, 0.0, 1.5); /* mostly too fast */
            if (u < 0.05 && i > 0)
                d[i].stamp = d[(int)(mc_prng_unit(&rng) * i)].stamp; /* repeat */
            else if (u < 0.15)
                d[i].stamp = t - mc_prng_range(&rng, 0.0, 3.0); /* back-dated */
            else
                d[i].stamp = t;
            d[i].arrival = t + (mc_prng_unit(&rng) < 0.3 ? mc_prng_range(&rng, 0.0, 2.0) : 0.0);
            d[i].index = i;
        }
        qsort(d, (size_t)n, sizeof d[0], by_arrival);
        mc_rate_init(&st, &c);
        for (i = 0; i < n; i++) {
            mc_result r;
            mc_rate_update(&st, &c, d[i].stamp, &r);
            if (r.reasons == 0) acc[n_acc++] = d[i].stamp;
        }
        CHECK(n_acc > 0);
        CHECK(conforms(&c, acc, n_acc));
    }
}

/* Abuse: fire at half the allowed rate, then send the missing actions with
   back-dated times. Only gaps inside the window can be filled, and the
   accepted actions still respect the rate. */
static void test_window_abuse_backfill(void)
{
    static double acc[128];
    mc_rate_config c;
    mc_rate_state st;
    mc_result r;
    size_t n_acc = 0;
    int i, filled = 0, stale = 0;
    window_config(&c, 1.05);
    mc_rate_init(&st, &c);
    for (i = 0; i <= 50; i++) { /* 0, 0.2, ..., 10.0 */
        mc_rate_update(&st, &c, 0.2 * i, &r);
        if (r.reasons == 0) acc[n_acc++] = 0.2 * i;
    }
    CHECK(n_acc == 51);
    for (i = 49; i >= 0; i--) { /* 9.9, 9.7, ..., 0.1 */
        const double t = 0.2 * i + 0.1;
        mc_rate_update(&st, &c, t, &r);
        if (r.reasons == 0) {
            acc[n_acc++] = t;
            filled++;
        }
        if (r.reasons == MC_REASON_STALE) stale++;
    }
    CHECK(filled == 5); /* 9.1 .. 9.9, the gaps in the last 1.05 s */
    CHECK(stale == 45);
    CHECK(conforms(&c, acc, n_acc));
    /* Trying again gets nothing through: the gaps are full. */
    filled = 0;
    for (i = 49; i >= 0; i--) {
        mc_rate_update(&st, &c, 0.2 * i + 0.1, &r);
        if (!(r.reasons & MC_RATE_REJECT_MASK)) filled++;
    }
    CHECK(filled == 0);
}

/* Abuse: rapid fire delivered out of order on purpose. A late action that
   doesn't fit is charged like an early one, so shuffling doesn't hide the
   cheat, and no arrival order gets more actions through than time order. */
static void test_window_abuse_shuffled_rapid_fire(void)
{
    static const double factors[] = {1.5, 2.0};
    static double stamps[600], acc[600];
    int f;
    for (f = 0; f < 2; f++) {
        mc_rate_config c;
        mc_rate_state in_order, shuffled;
        mc_result r;
        double first_in = -1.0, first_sh = -1.0;
        size_t n_acc = 0;
        uint64_t acc_in = 0;
        int i, n = 600;
        window_config(&c, 1.0);
        for (i = 0; i < n; i++) stamps[i] = 0.1 / factors[f] * i;
        mc_rate_init(&in_order, &c);
        mc_rate_init(&shuffled, &c);
        for (i = 0; i < n; i++) {
            mc_rate_update(&in_order, &c, stamps[i], &r);
            if (r.reasons == 0) acc_in++;
            if (r.verdict == MC_VERDICT_VIOLATION && first_in < 0.0) first_in = stamps[i];
        }
        for (i = 0; i < n; i++) { /* every block of 8 newest first */
            const int k = (i / 8) * 8 + 7 - i % 8;
            mc_rate_update(&shuffled, &c, stamps[k], &r);
            if (r.reasons == 0) acc[n_acc++] = stamps[k];
            if (r.verdict == MC_VERDICT_VIOLATION && first_sh < 0.0) first_sh = stamps[k];
        }
        CHECK(first_in > 0.0 && first_sh > 0.0 && first_sh <= first_in + 1.0);
        CHECK(n_acc <= acc_in);
        CHECK(conforms(&c, acc, n_acc));
    }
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
    RUN(test_reorder_accepts_late_action);
    RUN(test_reorder_before_first_action);
    RUN(test_reorder_checks_both_neighbours);
    RUN(test_reorder_window_limit);
    RUN(test_reorder_history_limit);
    RUN(test_reorder_full_history_oldest);
    RUN(test_reorder_duplicates);
    RUN(test_reorder_window_toggled);
    RUN(test_property_window_in_order_identical);
    RUN(test_property_window_reordered_honest);
    RUN(test_property_window_accepted_conform);
    RUN(test_window_abuse_backfill);
    RUN(test_window_abuse_shuffled_rapid_fire);
    TEST_MAIN_END();
}
