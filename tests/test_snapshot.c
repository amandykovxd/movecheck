/* SPDX-License-Identifier: MIT
 *
 * Saving and loading state: the byte layout, sessions that are handed over in
 * the middle, and damaged snapshots. A damaged snapshot has to be rejected
 * without touching the output, or load into a state that is no more lenient
 * than what the checker itself could have reached. The checks for the latter
 * are written here from scratch and use the update functions, not the
 * library's own validation.
 */
#include "movecheck/movecheck.h"
#include "mc_test.h"
#include "mc_prng.h"

#include <string.h>

#define TICK (1.0 / 60.0)
#define MAX_SIZE MC_MOVE_STATE_SERIALIZED_SIZE

/* ---------------------------------------------------------------------- */
/* The checkers behind one interface                                      */
/* ---------------------------------------------------------------------- */

typedef union any_state {
    mc_clock_state clock;
    mc_move_state move;
} any_state;

typedef struct checker {
    const char *name;
    size_t state_size;
    size_t (*size)(const any_state *st);
    int (*save)(const any_state *st, const void *cfg, uint8_t *buf, size_t size);
    int (*load)(any_state *st, const void *cfg, const uint8_t *buf, size_t size);
    /* Nonzero if a loaded state is sane and no more lenient than it may be. */
    int (*sane)(const any_state *st, const void *cfg);
} checker;

static size_t clock_size(const any_state *st) { return mc_clock_state_serialized_size(&st->clock); }
static size_t move_size(const any_state *st) { return mc_move_state_serialized_size(&st->move); }

static int clock_save(const any_state *st, const void *cfg, uint8_t *buf, size_t size)
{
    return mc_clock_state_serialize(&st->clock, (const mc_clock_config *)cfg, buf, size);
}
static int move_save(const any_state *st, const void *cfg, uint8_t *buf, size_t size)
{
    return mc_move_state_serialize(&st->move, (const mc_move_config *)cfg, buf, size);
}
static int clock_load(any_state *st, const void *cfg, const uint8_t *buf, size_t size)
{
    return mc_clock_state_deserialize(&st->clock, (const mc_clock_config *)cfg, buf, size);
}
static int move_load(any_state *st, const void *cfg, const uint8_t *buf, size_t size)
{
    return mc_move_state_deserialize(&st->move, (const mc_move_config *)cfg, buf, size);
}
static int in_range(double x, double lo, double hi) { return isfinite(x) && x >= lo && x <= hi; }

/* Packets until a clock running at 2x is flagged. */
static int clock_probe(mc_clock_state *st, const mc_clock_config *cfg)
{
    double client = st->last_client, server = st->last_server;
    int i;
    for (i = 1; i < 1000; i++) {
        client += 2.0 * TICK;
        server += TICK;
        if (mc_clock_update(st, cfg, client, server, NULL) == MC_VERDICT_VIOLATION) break;
    }
    return i;
}

static int clock_sane(const any_state *any, const void *config)
{
    const mc_clock_config *cfg = (const mc_clock_config *)config;
    const mc_clock_state *s = &any->clock;
    mc_clock_state best, fresh;

    if (!in_range(s->credit, -cfg->credit_cap, cfg->credit_cap) || !isfinite(s->rate)) return 0;
    if (!in_range(s->last_server, -cfg->max_time, cfg->max_time) ||
        !in_range(s->last_client, -cfg->max_time, cfg->max_time))
        return 0;

    /* The most credit the checker leaves a client that is at last_client at
       last_server: a full bucket when the rate window started, all client
       time claimed at once, and the server time passing after that. */
    mc_clock_init(&best, cfg);
    if (s->initialized) {
        mc_clock_update(&best, cfg, s->win_client, s->win_server, NULL);
        mc_clock_update(&best, cfg, s->last_client, s->win_server, NULL);
        mc_clock_update(&best, cfg, s->last_client, s->last_server, NULL);
    }
    if (best.invalid || s->credit > best.credit + 1e-5) return 0;

    /* A speedhack is caught as fast as on a new state (one packet more if
       the first one only sets the reference). */
    mc_clock_init(&fresh, cfg);
    mc_clock_update(&fresh, cfg, 0.0, 0.0, NULL);
    best = *s;
    return clock_probe(&best, cfg) <= clock_probe(&fresh, cfg) + 1;
}

/* Samples until a player at twice the speed limit of state 0 is flagged.
   Moves towards x = 0, so that it can't run into max_coord. */
static int move_probe(mc_move_state *st, const mc_move_config *cfg)
{
    const double step = (st->last_pos[0] > 0.0 ? -2.0 : 2.0) * cfg->states[0].max_speed * TICK;
    mc_move_sample s;
    int i;
    memset(&s, 0, sizeof s);
    memcpy(s.pos, st->last_pos, sizeof s.pos);
    s.client_time = st->last_client;
    s.server_time = st->last_server;
    for (i = 1; i < 1000; i++) {
        s.client_time += TICK;
        s.server_time += TICK;
        s.pos[0] += step;
        if (mc_move_update(st, cfg, &s, NULL) == MC_VERDICT_VIOLATION) break;
    }
    return i;
}

static int move_sane(const any_state *any, const void *config)
{
    const mc_move_config *cfg = (const mc_move_config *)config;
    const mc_move_state *s = &any->move;
    const double max_debt = 2.0 * cfg->budget;
    const int grace = (int)(cfg->state_grace / TICK) + 1;
    mc_move_state fresh, copy;
    mc_move_sample first;
    int k;

    if (s->cur_state >= cfg->state_count || s->prev_state >= cfg->state_count) return 0;
    if (!in_range(s->speed_debt, 0.0, max_debt) || !in_range(s->vertical_debt, 0.0, max_debt) ||
        !in_range(s->penalty_debt, 0.0, max_debt))
        return 0;
    for (k = 0; k < 3; k++)
        if (!in_range(s->last_pos[k], -cfg->max_coord, cfg->max_coord)) return 0;
    if (!isfinite(s->last_vel[0]) || !isfinite(s->last_vel[1]) || !isfinite(s->ground_height) ||
        !isfinite(s->air_time) || !isfinite(s->rise_excess))
        return 0;

    /* A speed cheat is caught as fast as on a new state, plus the grace
       window if the state says that the movement state has just changed. */
    memset(&first, 0, sizeof first);
    mc_move_init(&fresh, cfg);
    mc_move_update(&fresh, cfg, &first, NULL);
    copy = *s;
    return move_probe(&copy, cfg) <= move_probe(&fresh, cfg) + grace + 1;
}

static const checker CLOCK = {"clock", sizeof(mc_clock_state), clock_size,
                              clock_save, clock_load, clock_sane};
static const checker MOVE = {"move", sizeof(mc_move_state), move_size,
                             move_save, move_load, move_sane};

/* Loads from a heap copy of exactly the given size, so that the sanitizers
   see any read past the end, into a state filled with a pattern, which has to
   survive a failure. */
static int load(const checker *c, const void *cfg, const uint8_t *bytes, size_t size, any_state *out)
{
    uint8_t *exact = (uint8_t *)malloc(size ? size : 1u);
    any_state before;
    int rc;
    if (!exact) abort();
    memcpy(exact, bytes, size);
    memset(&before, 0xa5, sizeof before);
    memcpy(out, &before, sizeof before);
    rc = c->load(out, cfg, exact, size);
    free(exact);
    CHECK(rc == 0 || rc == -1);
    if (rc != 0) CHECK(memcmp(out, &before, sizeof before) == 0);
    return rc;
}

/* ---------------------------------------------------------------------- */
/* Simulated sessions                                                     */
/* ---------------------------------------------------------------------- */

#define SESSION 12000 /* steps */

typedef struct session {
    mc_prng rng;
    double client, server;
    double pos[3], vz;            /* move */
} session;

static void session_start(session *s, uint64_t seed)
{
    memset(s, 0, sizeof *s);
    mc_prng_seed(&s->rng, seed);
    s->client = 50.0;
    s->server = 1000.0;
}

static double session_garbage(session *s)
{
    switch (mc_prng_next(&s->rng) % 5u) {
    case 0: return NAN;
    case 1: return INFINITY;
    case 2: return -INFINITY;
    case 3: return 1e300;
    default: return -2e9;
    }
}

/* Client and server time of the next packet: jitter, some packets late or
   repeated, garbage, and a speedhack from step 6000 to 6300. */
static void session_times(session *s, int step, double *client, double *server)
{
    const double u = mc_prng_unit(&s->rng);
    s->client += (step >= 6000 && step < 6300 ? 1.6 : 1.0) * TICK;
    s->server += 2.0 * TICK * mc_prng_unit(&s->rng);
    *client = s->client;
    *server = s->server;
    if (u < 0.04) *client -= mc_prng_range(&s->rng, 0.0, 0.1);
    else if (u < 0.05) *client = session_garbage(s);
    else if (u < 0.055) *server -= 1.0;
}

static void clock_step(session *s, int step, const mc_clock_config *cfg, mc_clock_state *st, int n,
                       mc_result *res)
{
    double client, server;
    const int resync = mc_prng_unit(&s->rng) < 0.001;
    int k;
    session_times(s, step, &client, &server);
    for (k = 0; k < n; k++) {
        if (resync) mc_clock_resync(&st[k], cfg, client, server);
        mc_clock_update(&st[k], cfg, client, server, &res[k]);
    }
}

static double flat_ground(void *user, const double pos[3])
{
    (void)user;
    return pos[2];
}

static void move_step(session *s, int step, const mc_move_config *cfg, mc_move_state *st, int n,
                      mc_result *res)
{
    const double speed = step >= 8000 && step < 8200 ? 9.0 : 5.0;
    mc_move_sample m;
    const int correct = mc_prng_unit(&s->rng) < 0.005;
    int k;
    memset(&m, 0, sizeof m);
    session_times(s, step, &m.client_time, &m.server_time);
    s->pos[0] += speed * TICK * mc_prng_range(&s->rng, 0.2, 1.0);
    s->pos[1] += speed * TICK * mc_prng_range(&s->rng, -0.5, 0.5);
    if (s->pos[2] <= 0.0 && mc_prng_unit(&s->rng) < 0.02) s->vz = step % 7 ? 5.0 : 9.0;
    s->pos[2] += s->vz * TICK;
    s->vz -= 9.81 * TICK;
    if (s->pos[2] <= 0.0) s->pos[2] = 0.0, s->vz = 0.0;
    if (step % 2500 == 2400) s->pos[0] += 25.0; /* teleport */
    memcpy(m.pos, s->pos, sizeof m.pos);
    if (mc_prng_unit(&s->rng) < 0.003) m.pos[step % 3] = session_garbage(s);
    m.state = (step / 400) % 3 == 1;
    if (step % 3100 == 3000) m.flags = MC_SAMPLE_TELEPORT_OK;
    if (mc_prng_unit(&s->rng) < 0.01) m.extra_allowance = 0.5;
    for (k = 0; k < n; k++) {
        mc_move_update(&st[k], cfg, &m, &res[k]);
        if (correct) mc_move_set_position(&st[k], cfg, s->pos);
    }
}

static mc_clock_config g_clock;
static mc_move_config g_move;

static void configs_init(void)
{
    mc_clock_config_default(&g_clock);
    mc_move_config_default(&g_move);
    g_move.state_count = 2;
    g_move.states[0].max_accel = 40.0;
    g_move.states[1] = g_move.states[0];
    g_move.states[1].max_speed = 9.0;
    g_move.hooks.ground_distance = flat_ground;
    CHECK(mc_clock_config_validate(&g_clock) == 0);
    CHECK(mc_move_config_validate(&g_move) == 0);
}

/* Valid snapshots from different points of the sessions, for the tests that
   damage them. */
typedef struct sample {
    const checker *c;
    const void *cfg;
    const char *what;
    size_t size;
    uint8_t bytes[MAX_SIZE];
} sample;

static sample g_samples[24];
static int g_n_samples;

static void sample_add(const checker *c, const void *cfg, const char *what, const void *st)
{
    sample *s = &g_samples[g_n_samples];
    any_state any;
    if (g_n_samples >= (int)(sizeof g_samples / sizeof g_samples[0])) abort();
    memset(&any, 0, sizeof any);
    memcpy(&any, st, c->state_size);
    s->c = c;
    s->cfg = cfg;
    s->what = what;
    s->size = c->size(&any);
    CHECK(s->size > 0 && s->size <= sizeof s->bytes);
    CHECK(c->save(&any, cfg, s->bytes, s->size) == 0);
    g_n_samples++;
}

static void collect_clock_samples(void)
{
    mc_clock_state st;
    session s;
    mc_result r;
    int i;
    mc_clock_init(&st, &g_clock);
    sample_add(&CLOCK, &g_clock, "new", &st);
    mc_clock_update(&st, &g_clock, NAN, 0.0, &r);
    sample_add(&CLOCK, &g_clock, "only invalid input", &st);
    session_start(&s, 11);
    for (i = 0; i < 6100; i++) {
        clock_step(&s, i, &g_clock, &st, 1, &r);
        if (i == 5000) sample_add(&CLOCK, &g_clock, "honest", &st);
    }
    CHECK(r.verdict == MC_VERDICT_VIOLATION);
    sample_add(&CLOCK, &g_clock, "speedhack", &st);
}

static void collect_move_samples(void)
{
    mc_move_state st;
    session s;
    mc_result r;
    int i;
    mc_move_init(&st, &g_move);
    sample_add(&MOVE, &g_move, "new", &st);
    mc_move_update(&st, &g_move, NULL, &r);
    sample_add(&MOVE, &g_move, "only invalid input", &st);
    session_start(&s, 12);
    for (i = 0; i < 8100; i++) {
        move_step(&s, i, &g_move, &st, 1, &r);
        if (i == 2000) sample_add(&MOVE, &g_move, "honest", &st);
    }
    CHECK(st.speed_debt > 0.0 && st.penalty_debt > 0.0 && st.teleports > 0);
    sample_add(&MOVE, &g_move, "speed cheat", &st);
}

/* ---------------------------------------------------------------------- */
/* Layout                                                                 */
/* ---------------------------------------------------------------------- */

/* Written with an independent implementation of the documented layout. If
   one of these has to change, so does the version byte. */
static const uint8_t golden_clock[] = {
    0x43, 0x01,                                     /* tag 'C', version 1 */
    0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0x59, 0x40, /* last_server 100.5 */
    0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x54, 0x40, /* last_client 80.25 */
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xd8, 0x3f, /* credit 0.375 */
    0x00, 0x00, 0x00, 0x00, 0x00, 0xc0, 0x58, 0x40, /* win_server 99.0 */
    0x00, 0x00, 0x00, 0x00, 0x00, 0xc0, 0x53, 0x40, /* win_client 79.0 */
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xf1, 0x3f, /* rate 1.0625 */
    0x01, 0x00, 0x00, 0x00,                         /* has_rate 1 */
    0x01, 0x00, 0x00, 0x00,                         /* initialized 1 */
    0x07, 0x00, 0x00, 0x00,                         /* reasons_seen 0x7 */
    0x03, 0x02, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, /* packets 0x10203 */
    0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, /* invalid 2 */
    0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, /* stale 3 */
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, /* resyncs 1 */
};
static const uint8_t golden_move[] = {
    0x4d, 0x01,                                     /* tag 'M', version 1 */
    0x02, 0x00, 0x00, 0x00,                         /* up_axis 2 */
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x29, 0x40, /* last_client 12.5 */
    0x00, 0x00, 0x00, 0x00, 0x00, 0x60, 0x44, 0x40, /* last_server 40.75 */
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xf8, 0x3f, /* last_pos[0] 1.5 */
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0xc0, /* last_pos[1] -2.25 */
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x08, 0x40, /* last_pos[2] 3.0 */
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x40, /* last_vel[0] 4.0 */
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xe0, 0xbf, /* last_vel[1] -0.5 */
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xd0, 0x3f, /* speed_debt 0.25 */
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xe0, 0x3f, /* vertical_debt 0.5 */
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xc0, 0x3f, /* penalty_debt 0.125 */
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x40, /* ground_height 2.0 */
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xe8, 0x3f, /* air_time 0.75 */
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xb0, 0x3f, /* rise_excess 0.0625 */
    0x00, 0x00, 0x00, 0x00, 0x00, 0x80, 0x28, 0x40, /* state_change_time 12.25 */
    0x01, 0x00, 0x00, 0x00,                         /* cur_state 1 */
    0x00, 0x00, 0x00, 0x00,                         /* prev_state 0 */
    0x01, 0x00, 0x00, 0x00,                         /* has_vel 1 */
    0x01, 0x00, 0x00, 0x00,                         /* initialized 1 */
    0x7b, 0x00, 0x00, 0x00,                         /* reasons_seen 0x7b */
    0xe8, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, /* samples 1000 */
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, /* invalid 1 */
    0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, /* stale 2 */
    0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, /* teleports 4 */
};
static void test_golden_clock(void)
{
    any_state st;
    uint8_t buf[MAX_SIZE];
    const mc_clock_state *s = &st.clock;
    CHECK(load(&CLOCK, &g_clock, golden_clock, sizeof golden_clock, &st) == 0);
    CHECK(s->last_server == 100.5 && s->last_client == 80.25 && s->credit == 0.375);
    CHECK(s->win_server == 99.0 && s->win_client == 79.0 && s->rate == 1.0625);
    CHECK(s->has_rate == 1 && s->initialized == 1 && s->reasons_seen == 0x7);
    CHECK(s->packets == 0x10203 && s->invalid == 2 && s->stale == 3 && s->resyncs == 1);
    CHECK(mc_clock_state_serialized_size(s) == sizeof golden_clock);
    CHECK(mc_clock_state_serialize(s, &g_clock, buf, sizeof buf) == 0);
    CHECK(memcmp(buf, golden_clock, sizeof golden_clock) == 0);
}

static void test_golden_move(void)
{
    any_state st;
    uint8_t buf[MAX_SIZE];
    const mc_move_state *s = &st.move;
    CHECK(load(&MOVE, &g_move, golden_move, sizeof golden_move, &st) == 0);
    CHECK(s->last_client == 12.5 && s->last_server == 40.75);
    CHECK(s->last_pos[0] == 1.5 && s->last_pos[1] == -2.25 && s->last_pos[2] == 3.0);
    CHECK(s->last_vel[0] == 4.0 && s->last_vel[1] == -0.5);
    CHECK(s->speed_debt == 0.25 && s->vertical_debt == 0.5 && s->penalty_debt == 0.125);
    CHECK(s->ground_height == 2.0 && s->air_time == 0.75 && s->rise_excess == 0.0625);
    CHECK(s->state_change_time == 12.25 && s->cur_state == 1 && s->prev_state == 0);
    CHECK(s->has_vel == 1 && s->initialized == 1 && s->reasons_seen == 0x7b);
    CHECK(s->samples == 1000 && s->invalid == 1 && s->stale == 2 && s->teleports == 4);
    CHECK(mc_move_state_serialized_size(s) == sizeof golden_move);
    CHECK(mc_move_state_serialize(s, &g_move, buf, sizeof buf) == 0);
    CHECK(memcmp(buf, golden_move, sizeof golden_move) == 0);
}

/* Exactly the announced number of bytes is written, and one byte less of room
   is refused without writing anything. */
static void test_buffer_size(void)
{
    int i;
    for (i = 0; i < g_n_samples; i++) {
        const sample *s = &g_samples[i];
        uint8_t buf[MAX_SIZE + 16];
        any_state st;
        size_t k, untouched = 0;
        CHECK(load(s->c, s->cfg, s->bytes, s->size, &st) == 0);
        CHECK(s->c->size(&st) == s->size);
        memset(buf, 0xcc, sizeof buf);
        CHECK(s->c->save(&st, s->cfg, buf, s->size - 1) == -1);
        for (k = 0; k < sizeof buf; k++) untouched += buf[k] == 0xcc;
        CHECK(untouched == sizeof buf);
        CHECK(s->c->save(&st, s->cfg, buf, s->size) == 0);
        CHECK(memcmp(buf, s->bytes, s->size) == 0);
        for (k = s->size, untouched = 0; k < sizeof buf; k++) untouched += buf[k] == 0xcc;
        CHECK(untouched == sizeof buf - s->size);
    }
}

/* The smallest and the largest snapshot of a checker among the samples. */
static void measure(const checker *c, size_t *lo, size_t *hi)
{
    int i;
    *lo = MAX_SIZE;
    *hi = 0;
    for (i = 0; i < g_n_samples; i++) {
        const size_t n = g_samples[i].size;
        if (g_samples[i].c != c) continue;
        if (n < *lo) *lo = n;
        if (n > *hi) *hi = n;
    }
}

static void test_clock_size(void)
{
    size_t lo, hi;
    CHECK(mc_clock_state_serialized_size(NULL) == 0);
    measure(&CLOCK, &lo, &hi);
    CHECK(lo == 94 && hi == MC_CLOCK_STATE_SERIALIZED_SIZE);
    printf("clock snapshot: %d bytes\n", (int)hi);
}

static void test_move_size(void)
{
    size_t lo, hi;
    CHECK(mc_move_state_serialized_size(NULL) == 0);
    measure(&MOVE, &lo, &hi);
    CHECK(lo == 170 && hi == MC_MOVE_STATE_SERIALIZED_SIZE);
    printf("move snapshot: %d bytes\n", (int)hi);
}

/* ---------------------------------------------------------------------- */
/* Handing a session over                                                 */
/* ---------------------------------------------------------------------- */

/* Moves a state through a snapshot into a struct full of garbage, as if on
   another server instance. */
static void hand_over(const checker *c, const void *cfg, void *state)
{
    uint8_t buf[MAX_SIZE];
    any_state st, loaded;
    memset(&st, 0, sizeof st);
    memcpy(&st, state, c->state_size);
    CHECK(c->save(&st, cfg, buf, sizeof buf) == 0);
    CHECK(load(c, cfg, buf, c->size(&st), &loaded) == 0);
    memcpy(state, &loaded, c->state_size);
}

static int same_result(const mc_result *a, const mc_result *b)
{
    return a->verdict == b->verdict && a->reasons == b->reasons &&
           memcmp(&a->score, &b->score, sizeof a->score) == 0;
}

/* Both states give the same snapshot, i.e. all fields are the same bits. */
static int same_state(const checker *c, const void *cfg, const void *a, const void *b)
{
    uint8_t bytes[2][MAX_SIZE];
    any_state st[2];
    memset(st, 0, sizeof st);
    memcpy(&st[0], a, c->state_size);
    memcpy(&st[1], b, c->state_size);
    if (c->save(&st[0], cfg, bytes[0], MAX_SIZE) != 0 || c->save(&st[1], cfg, bytes[1], MAX_SIZE) != 0)
        return 0;
    return c->size(&st[0]) == c->size(&st[1]) && memcmp(bytes[0], bytes[1], c->size(&st[0])) == 0;
}

/* st[0] runs through, st[1] is handed over once in the middle of the session,
   and st[2] again and again. All give bit-identical results. */
#define N_RUNS 3

static int due(int step, int run)
{
    return run == 1 ? step == SESSION / 2 + 50 : (run == 2 && step % 7 == 3);
}

static void test_handover_clock(void)
{
    mc_clock_state st[N_RUNS];
    session s;
    int i, k, same = 1, verdicts[3] = {0, 0, 0};
    for (k = 0; k < N_RUNS; k++) mc_clock_init(&st[k], &g_clock);
    session_start(&s, 1);
    for (i = 0; i < SESSION; i++) {
        mc_result r[N_RUNS];
        for (k = 1; k < N_RUNS; k++)
            if (due(i, k)) hand_over(&CLOCK, &g_clock, &st[k]);
        clock_step(&s, i, &g_clock, st, N_RUNS, r);
        if (!same_result(&r[0], &r[1]) || !same_result(&r[0], &r[2])) same = 0;
        verdicts[r[0].verdict]++;
    }
    CHECK(same);
    CHECK(same_state(&CLOCK, &g_clock, &st[0], &st[1]));
    CHECK(same_state(&CLOCK, &g_clock, &st[0], &st[2]));
    CHECK(verdicts[0] > 100 && verdicts[1] > 100 && verdicts[2] > 100);
    CHECK(st[0].stale && st[0].invalid && st[0].resyncs && st[0].has_rate);
}

static void test_handover_move(void)
{
    mc_move_state st[N_RUNS];
    session s;
    int i, k, same = 1, verdicts[3] = {0, 0, 0};
    for (k = 0; k < N_RUNS; k++) mc_move_init(&st[k], &g_move);
    session_start(&s, 2);
    for (i = 0; i < SESSION; i++) {
        mc_result r[N_RUNS];
        for (k = 1; k < N_RUNS; k++)
            if (due(i, k)) hand_over(&MOVE, &g_move, &st[k]);
        move_step(&s, i, &g_move, st, N_RUNS, r);
        if (!same_result(&r[0], &r[1]) || !same_result(&r[0], &r[2])) same = 0;
        verdicts[r[0].verdict]++;
    }
    CHECK(same);
    CHECK(same_state(&MOVE, &g_move, &st[0], &st[1]));
    CHECK(same_state(&MOVE, &g_move, &st[0], &st[2]));
    CHECK(verdicts[0] > 100 && verdicts[1] > 100 && verdicts[2] > 100);
    CHECK(st[0].stale && st[0].invalid && st[0].teleports);
    CHECK((st[0].reasons_seen & (MC_REASON_ACCEL | MC_REASON_HOVER | MC_REASON_VERTICAL)) != 0);
}

/* ---------------------------------------------------------------------- */
/* Damaged snapshots                                                      */
/* ---------------------------------------------------------------------- */

static void test_truncated(void)
{
    int i;
    for (i = 0; i < g_n_samples; i++) {
        const sample *s = &g_samples[i];
        uint8_t longer[MAX_SIZE + 1];
        any_state st;
        size_t n;
        for (n = 0; n < s->size; n++) CHECK(load(s->c, s->cfg, s->bytes, n, &st) == -1);
        CHECK(load(s->c, s->cfg, s->bytes, s->size, &st) == 0);
        memcpy(longer, s->bytes, s->size);
        longer[s->size] = 0;
        CHECK(load(s->c, s->cfg, longer, s->size + 1, &st) == -1);
    }
}

static void test_tag_and_version(void)
{
    int i, k, v;
    for (i = 0; i < g_n_samples; i++) {
        const sample *s = &g_samples[i];
        uint8_t bytes[MAX_SIZE];
        any_state st;
        for (k = 0; k < 2; k++) {
            memcpy(bytes, s->bytes, s->size);
            for (v = 0; v < 256; v++) {
                bytes[k] = (uint8_t)v;
                CHECK(load(s->c, s->cfg, bytes, s->size, &st) == (v == s->bytes[k] ? 0 : -1));
            }
        }
    }
}

/* A snapshot of one checker doesn't load into another. */
static void test_other_checker(void)
{
    any_state st;
    int i, k;
    for (i = 0; i < g_n_samples; i++)
        for (k = 0; k < g_n_samples; k++) {
            const sample *from = &g_samples[i], *to = &g_samples[k];
            if (from->c != to->c) CHECK(load(to->c, to->cfg, from->bytes, from->size, &st) == -1);
        }
}

/* Every single-bit flip is either rejected or gives a state that is sane, not
   too lenient, and saves to exactly the bytes it was loaded from, so nothing
   in a snapshot is ignored. */
static void test_bit_flips(void)
{
    int i;
    printf("single-bit flips rejected:\n");
    for (i = 0; i < g_n_samples; i++) {
        const sample *s = &g_samples[i];
        uint8_t bytes[MAX_SIZE], again[MAX_SIZE];
        any_state st;
        size_t bit, rejected = 0;
        CHECK(load(s->c, s->cfg, s->bytes, s->size, &st) == 0 && s->c->sane(&st, s->cfg));
        for (bit = 0; bit < 8 * s->size; bit++) {
            memcpy(bytes, s->bytes, s->size);
            bytes[bit / 8] ^= (uint8_t)(1u << (bit % 8));
            if (load(s->c, s->cfg, bytes, s->size, &st) != 0) {
                rejected++;
                continue;
            }
            CHECK(s->c->sane(&st, s->cfg));
            CHECK(s->c->size(&st) == s->size && s->c->save(&st, s->cfg, again, s->size) == 0);
            CHECK(memcmp(again, bytes, s->size) == 0);
        }
        /* A new state is all zeros: any bit that is set is wrong. */
        if (strncmp(s->what, "new", 3) == 0) CHECK(rejected == 8 * s->size);
        printf("  %-5s %-24s %4d of %4d\n", s->c->name, s->what, (int)rejected, (int)(8 * s->size));
    }
}

static void put(uint8_t *p, uint64_t v, int n)
{
    int i;
    for (i = 0; i < n; i++) p[i] = (uint8_t)(v >> (8 * i));
}

static void put_f64(uint8_t *p, double v)
{
    uint64_t bits;
    memcpy(&bits, &v, sizeof bits);
    put(p, bits, 8);
}

/* Loads a snapshot with one field replaced: n is 4 or 8 for an integer, 0 for
   a double. */
static int load_patched(const checker *c, const void *cfg, const uint8_t *bytes, size_t size,
                        size_t offset, int n, uint64_t integer, double real)
{
    uint8_t patched[MAX_SIZE];
    any_state st;
    memcpy(patched, bytes, size);
    if (n == 0) put_f64(patched + offset, real);
    else put(patched + offset, integer, n);
    return load(c, cfg, patched, size, &st);
}

#define LOAD_F64(c, cfg, golden, offset, v) load_patched(&c, cfg, golden, sizeof golden, offset, 0, 0, v)
#define LOAD_U32(c, cfg, golden, offset, v) load_patched(&c, cfg, golden, sizeof golden, offset, 4, v, 0.0)
#define LOAD_U64(c, cfg, golden, offset, v) load_patched(&c, cfg, golden, sizeof golden, offset, 8, v, 0.0)

/* NaN and infinities in every double of every snapshot. */
static void test_non_finite(void)
{
    double bad[3];
    int i, k;
    bad[0] = NAN;
    bad[1] = INFINITY;
    bad[2] = -INFINITY;
    for (i = 0; i < g_n_samples; i++) {
        const sample *s = &g_samples[i];
        size_t offsets[64], n = 0, j;
        if (s->c == &CLOCK)
            for (j = 0; j < 6; j++) offsets[n++] = 2 + 8 * j;
        if (s->c == &MOVE)
            for (j = 0; j < 14; j++) offsets[n++] = 6 + 8 * j;
        for (j = 0; j < n; j++)
            for (k = 0; k < 3; k++)
                CHECK(load_patched(s->c, s->cfg, s->bytes, s->size, offsets[j], 0, 0, bad[k]) == -1);
    }
}

/* Each condition on its own, on the golden snapshots. The accepted values
   next to the rejected ones show where the limit is. */
static void test_clock_fields(void)
{
    enum { LAST_SERVER = 2, LAST_CLIENT = 10, CREDIT = 18, WIN_SERVER = 26, WIN_CLIENT = 34,
           CLOCK_RATE = 42, HAS_RATE = 50, INITIALIZED = 54, REASONS = 58, PACKETS = 62,
           INVALID = 70, STALE = 78, RESYNCS = 86 };
#define F64(offset, v) LOAD_F64(CLOCK, &g_clock, golden_clock, offset, v)
#define U32(offset, v) LOAD_U32(CLOCK, &g_clock, golden_clock, offset, v)
#define U64(offset, v) LOAD_U64(CLOCK, &g_clock, golden_clock, offset, v)
    uint8_t late[sizeof golden_clock];
    any_state st;

    CHECK(F64(CREDIT, 0.5) == 0 && F64(CREDIT, 0.5000001) == -1); /* credit_cap */
    CHECK(F64(CREDIT, -0.5) == 0 && F64(CREDIT, -0.5000001) == -1);
    CHECK(F64(LAST_SERVER, 98.99) == -1);  /* before the window started */
    CHECK(F64(LAST_SERVER, 100.99) == 0 && F64(LAST_SERVER, 101.0) == -1); /* window is over */
    CHECK(F64(LAST_CLIENT, 78.99) == -1);  /* before the window started */
    CHECK(F64(WIN_SERVER, 98.5) == -1 && F64(WIN_SERVER, 100.51) == -1);
    CHECK(F64(WIN_CLIENT, 80.26) == -1);
    CHECK(F64(LAST_CLIENT, 1e9) == 0 && F64(LAST_CLIENT, 1.1e9) == -1); /* max_time */
    CHECK(F64(WIN_CLIENT, -1e9) == 0 && F64(WIN_CLIENT, -1.1e9) == -1);
    CHECK(F64(CLOCK_RATE, 0.0) == 0 && F64(CLOCK_RATE, -0.01) == -1);
    CHECK(F64(CLOCK_RATE, 1e9) == 0 && F64(CLOCK_RATE, 1.001e9) == -1); /* 2 * max_time / rate_window */
    CHECK(U32(HAS_RATE, 0) == -1);         /* but there is a rate */
    CHECK(U32(HAS_RATE, 2) == -1 && U32(INITIALIZED, 2) == -1 && U32(INITIALIZED, 0) == -1);
    CHECK(U32(REASONS, 0x3) == 0);         /* CLOCK_AHEAD has no counter to compare with */
    CHECK(U32(REASONS, 0x6) == -1 && U32(REASONS, 0x5) == -1); /* invalid, stale not counted */
    CHECK(U32(REASONS, 0xf) == -1);        /* SPEED is not one of its reasons */
    CHECK(U64(INVALID, 0) == -1 && U64(STALE, 0) == -1);
    CHECK(U64(PACKETS, 3) == 0 && U64(PACKETS, 2) == -1); /* 3 of them stale */
    CHECK(U64(RESYNCS, 0) == 0);
    CHECK(U64(PACKETS, (uint64_t)1 << 53) == 0 && U64(PACKETS, ((uint64_t)1 << 53) + 1) == -1);
    CHECK(U64(INVALID, ((uint64_t)1 << 53) + 1) == -1 && U64(STALE, ((uint64_t)1 << 53) + 1) == -1);
    CHECK(U64(RESYNCS, ((uint64_t)1 << 53) + 1) == -1);

    /* Without a resync, the first packet is not a stale one. */
    memcpy(late, golden_clock, sizeof late);
    put(late + RESYNCS, 0, 8);
    put(late + PACKETS, 4, 8);
    CHECK(load(&CLOCK, &g_clock, late, sizeof late, &st) == 0);
    put(late + PACKETS, 3, 8);
    CHECK(load(&CLOCK, &g_clock, late, sizeof late, &st) == -1);

    /* Both server times out of range by the same amount, in a window in which
       the client claimed nothing. */
    memcpy(late, golden_clock, sizeof late);
    put_f64(late + WIN_CLIENT, 80.25);
    put_f64(late + WIN_SERVER, 1e9 - 0.5);
    CHECK(LOAD_F64(CLOCK, &g_clock, late, LAST_SERVER, 1e9) == 0);
    CHECK(LOAD_F64(CLOCK, &g_clock, late, LAST_SERVER, 1e9 + 0.5) == -1);
    put_f64(late + LAST_SERVER, -1e9 + 0.5);
    CHECK(LOAD_F64(CLOCK, &g_clock, late, WIN_SERVER, -1e9) == 0);
    CHECK(LOAD_F64(CLOCK, &g_clock, late, WIN_SERVER, -1e9 - 0.5) == -1);

    /* The window can't start after the last packet. */
    memcpy(late, golden_clock, sizeof late);
    put_f64(late + WIN_CLIENT, 80.25);
    CHECK(LOAD_F64(CLOCK, &g_clock, late, WIN_SERVER, 100.5) == 0);
    CHECK(LOAD_F64(CLOCK, &g_clock, late, WIN_SERVER, 100.51) == -1);

    /* 0.3 s into the window (0.303 s allowed) the client has claimed 0.75 s:
       at most 0.5 + 0.303 - 0.75 = 0.053 s of credit can be left, although
       credit_cap is 0.5. */
    memcpy(late, golden_clock, sizeof late);
    put_f64(late + LAST_SERVER, 99.3);
    put_f64(late + LAST_CLIENT, 79.75);
    CHECK(LOAD_F64(CLOCK, &g_clock, late, CREDIT, 0.0529) == 0);
    CHECK(LOAD_F64(CLOCK, &g_clock, late, CREDIT, 0.0531) == -1);
    CHECK(LOAD_F64(CLOCK, &g_clock, late, LAST_CLIENT, 1000.0) == -1); /* jumped ahead for free */
#undef F64
#undef U32
#undef U64
}

static void test_move_fields(void)
{
    enum { UP_AXIS = 2, LAST_CLIENT = 6, LAST_SERVER = 14, POS = 22, VEL = 46, SPEED_DEBT = 62,
           GROUND = 86, AIR_TIME = 94, RISE = 102, CHANGE = 110, CUR = 118, PREV = 122,
           HAS_VEL = 126, INITIALIZED = 130, REASONS = 134, SAMPLES = 138, INVALID = 146,
           STALE = 154, TELEPORTS = 162 };
#define F64(offset, v) LOAD_F64(MOVE, &g_move, golden_move, offset, v)
#define U32(offset, v) LOAD_U32(MOVE, &g_move, golden_move, offset, v)
#define U64(offset, v) LOAD_U64(MOVE, &g_move, golden_move, offset, v)
    const uint64_t too_many = ((uint64_t)1 << 53) + 1;
    int k;

    CHECK(U32(UP_AXIS, 1) == -1);
    CHECK(U32(CUR, 2) == -1 && U32(PREV, 2) == -1); /* state_count is 2 */
    CHECK(U32(CUR, 0xffffffffu) == -1 && U32(PREV, 0xffffffffu) == -1);
    CHECK(F64(CHANGE, 12.5) == 0 && F64(CHANGE, 12.6) == -1); /* after the last sample */
    CHECK(F64(CHANGE, -1.1e9) == -1);
    CHECK(F64(LAST_CLIENT, 12.2) == -1);
    CHECK(F64(LAST_CLIENT, 1e9) == 0 && F64(LAST_CLIENT, 1.1e9) == -1);
    CHECK(F64(LAST_SERVER, -1e9) == 0 && F64(LAST_SERVER, -1.1e9) == -1);
    for (k = 0; k < 3; k++) CHECK(F64(POS + 8 * k, -1e7) == 0 && F64(POS + 8 * k, 1.1e7) == -1);
    for (k = 0; k < 2; k++) CHECK(F64(VEL + 8 * k, 2e10) == 0 && F64(VEL + 8 * k, 2.1e10) == -1);
    CHECK(F64(GROUND, 1e7) == 0 && F64(GROUND, 1.1e7) == -1);
    for (k = 0; k < 3; k++) {
        const size_t debt = SPEED_DEBT + 8 * (size_t)k;
        CHECK(F64(debt, 4.0) == 0 && F64(debt, 4.01) == -1 && F64(debt, -0.01) == -1); /* 2 * budget */
    }
    CHECK(F64(AIR_TIME, -0.01) == -1 && F64(AIR_TIME, 1.0) == 0);
    CHECK(F64(AIR_TIME, 1.01) == -1);      /* hovering without having been flagged */
    CHECK(F64(RISE, -0.01) == -1 && F64(RISE, 2e7) == 0 && F64(RISE, 2.1e7) == -1);
    CHECK(U32(HAS_VEL, 0) == 0 && U32(HAS_VEL, 2) == -1);
    CHECK(U32(INITIALIZED, 0) == -1 && U32(INITIALIZED, 2) == -1);
    CHECK(U32(REASONS, 0x27b) == -1);      /* RATE is not one of its reasons */
    CHECK(U32(REASONS, 0x7a) == -1 && U32(REASONS, 0x79) == -1 && U32(REASONS, 0x5b) == -1);
    CHECK(U32(REASONS, 0x73) == -1);       /* speed debt, but SPEED never raised */
    CHECK(U32(REASONS, 0x3b) == -1);       /* vertical debt and rise, but not VERTICAL */
    CHECK(U32(REASONS, 0x6b) == 0);        /* the penalty may come from VERTICAL */
    CHECK(U64(INVALID, 0) == -1 && U64(STALE, 0) == -1 && U64(TELEPORTS, 0) == -1);
    CHECK(U64(SAMPLES, 7) == 0 && U64(SAMPLES, 6) == -1); /* 1 + 2 stale + 4 teleports */
    CHECK(U64(SAMPLES, too_many) == -1 && U64(INVALID, too_many) == -1 && U64(STALE, too_many) == -1 &&
          U64(TELEPORTS, too_many) == -1);
#undef F64
#undef U32
#undef U64
}

static void test_move_reasons(void)
{
    /* One raised value at a time, with and without a reason for it. */
    static const struct { size_t offset; double value; uint32_t with, without; } cases[] = {
        {62, 1.0, MC_REASON_SPEED, MC_REASON_VERTICAL},      /* speed_debt */
        {70, 1.0, MC_REASON_VERTICAL, MC_REASON_SPEED},      /* vertical_debt */
        {78, 1.0, MC_REASON_ACCEL, MC_REASON_SPEED},         /* penalty_debt */
        {78, 1.0, MC_REASON_COLLISION, 0},
        {94, 1.5, MC_REASON_HOVER, MC_REASON_VERTICAL},      /* air_time > max_air_time */
        {102, 1.0, MC_REASON_VERTICAL, MC_REASON_HOVER},     /* rise_excess */
    };
    mc_move_sample first;
    any_state st;
    uint8_t clean[MC_MOVE_STATE_SERIALIZED_SIZE];
    size_t i;
    memset(&st, 0, sizeof st);
    memset(&first, 0, sizeof first);
    mc_move_init(&st.move, &g_move);
    mc_move_update(&st.move, &g_move, &first, NULL);
    CHECK(mc_move_state_serialize(&st.move, &g_move, clean, sizeof clean) == 0);
    for (i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        uint8_t bytes[sizeof clean];
        memcpy(bytes, clean, sizeof bytes);
        put(bytes + 134, cases[i].with, 4);
        CHECK(LOAD_F64(MOVE, &g_move, bytes, cases[i].offset, cases[i].value) == 0);
        put(bytes + 134, cases[i].without, 4);
        CHECK(LOAD_F64(MOVE, &g_move, bytes, cases[i].offset, cases[i].value) == -1);
        CHECK(load(&MOVE, &g_move, bytes, sizeof bytes, &st) == 0); /* the reason alone is fine */
    }
    /* A teleport is an excess of speed or of vertical speed. */
    put(clean + 138, 2, 8);
    put(clean + 162, 1, 8);
    put(clean + 134, MC_REASON_TELEPORT, 4);
    CHECK(load(&MOVE, &g_move, clean, sizeof clean, &st) == -1);
    put(clean + 134, MC_REASON_TELEPORT | MC_REASON_SPEED, 4);
    CHECK(load(&MOVE, &g_move, clean, sizeof clean, &st) == 0);
}

/* ---------------------------------------------------------------------- */
/* Config                                                                 */
/* ---------------------------------------------------------------------- */

static void test_no_config(void)
{
    int i;
    for (i = 0; i < g_n_samples; i++) {
        const sample *s = &g_samples[i];
        uint8_t buf[MAX_SIZE];
        any_state st;
        CHECK(load(s->c, s->cfg, s->bytes, s->size, &st) == 0);
        CHECK(s->c->save(&st, NULL, buf, sizeof buf) == -1);
        CHECK(load(s->c, NULL, s->bytes, s->size, &st) == -1);
    }
}

/* The golden snapshots under configs that they don't fit, or that are invalid. */
static void test_other_clock_config(void)
{
    mc_clock_config cfg = g_clock;
    any_state st;
    cfg.credit_cap = 0.25; /* credit is 0.375 */
    CHECK(load(&CLOCK, &cfg, golden_clock, sizeof golden_clock, &st) == -1);
    cfg = g_clock;
    cfg.rate_window = 1.0; /* 1.5 s into the window */
    CHECK(load(&CLOCK, &cfg, golden_clock, sizeof golden_clock, &st) == -1);
    cfg = g_clock;
    cfg.max_time = 90.0;
    CHECK(load(&CLOCK, &cfg, golden_clock, sizeof golden_clock, &st) == -1);
    cfg = g_clock;
    cfg.credit_cap = NAN;
    CHECK(load(&CLOCK, &cfg, golden_clock, sizeof golden_clock, &st) == -1);
}

static void test_other_move_config(void)
{
    mc_move_config cfg = g_move;
    any_state st;
    cfg.state_count = 1; /* cur_state is 1 */
    CHECK(load(&MOVE, &cfg, golden_move, sizeof golden_move, &st) == -1);
    cfg = g_move;
    cfg.up_axis = 1;
    CHECK(load(&MOVE, &cfg, golden_move, sizeof golden_move, &st) == -1);
    cfg = g_move;
    cfg.budget = 0.2; /* vertical_debt is 0.5 */
    CHECK(load(&MOVE, &cfg, golden_move, sizeof golden_move, &st) == -1);
    cfg = g_move;
    cfg.state_count = MC_MAX_MOVE_STATES + 1;
    CHECK(load(&MOVE, &cfg, golden_move, sizeof golden_move, &st) == -1);
}

/* ---------------------------------------------------------------------- */
/* Arguments                                                              */
/* ---------------------------------------------------------------------- */

/* A state that no update can have left behind: it isn't saved, and nothing is
   written. */
static void check_not_saved(const checker *c, const void *cfg, const any_state *st)
{
    uint8_t buf[MAX_SIZE], before[MAX_SIZE];
    memset(buf, 0xcc, sizeof buf);
    memcpy(before, buf, sizeof buf);
    CHECK(c->save(st, cfg, buf, sizeof buf) == -1);
    CHECK(memcmp(buf, before, sizeof buf) == 0);
}

static void test_bad_clock_arguments(void)
{
    uint8_t buf[MAX_SIZE];
    any_state st;
    memset(&st, 0xa5, sizeof st); /* nobody initialized it */
    check_not_saved(&CLOCK, &g_clock, &st);
    CHECK(load(&CLOCK, &g_clock, golden_clock, sizeof golden_clock, &st) == 0);
    CHECK(mc_clock_state_serialize(NULL, &g_clock, buf, sizeof buf) == -1);
    CHECK(mc_clock_state_serialize(&st.clock, &g_clock, NULL, sizeof buf) == -1);
    CHECK(mc_clock_state_deserialize(NULL, &g_clock, golden_clock, sizeof golden_clock) == -1);
    CHECK(mc_clock_state_deserialize(&st.clock, &g_clock, NULL, sizeof golden_clock) == -1);
    st.clock.credit = NAN;
    check_not_saved(&CLOCK, &g_clock, &st);
}

static void test_bad_move_arguments(void)
{
    uint8_t buf[MAX_SIZE];
    any_state st;
    memset(&st, 0xa5, sizeof st);
    check_not_saved(&MOVE, &g_move, &st);
    CHECK(load(&MOVE, &g_move, golden_move, sizeof golden_move, &st) == 0);
    CHECK(mc_move_state_serialize(NULL, &g_move, buf, sizeof buf) == -1);
    CHECK(mc_move_state_serialize(&st.move, &g_move, NULL, sizeof buf) == -1);
    CHECK(mc_move_state_deserialize(NULL, &g_move, golden_move, sizeof golden_move) == -1);
    CHECK(mc_move_state_deserialize(&st.move, &g_move, NULL, sizeof golden_move) == -1);
    st.move.cur_state = 2; /* state_count is 2 */
    check_not_saved(&MOVE, &g_move, &st);
}

int main(void)
{
    configs_init();
    collect_clock_samples();
    collect_move_samples();
    RUN(test_golden_clock);
    RUN(test_golden_move);
    RUN(test_buffer_size);
    RUN(test_clock_size);
    RUN(test_move_size);
    RUN(test_handover_clock);
    RUN(test_handover_move);
    RUN(test_truncated);
    RUN(test_tag_and_version);
    RUN(test_other_checker);
    RUN(test_bit_flips);
    RUN(test_non_finite);
    RUN(test_clock_fields);
    RUN(test_move_fields);
    RUN(test_move_reasons);
    RUN(test_no_config);
    RUN(test_other_clock_config);
    RUN(test_other_move_config);
    RUN(test_bad_clock_arguments);
    RUN(test_bad_move_arguments);
    TEST_MAIN_END();
}
