/* SPDX-License-Identifier: MIT
 *
 * libFuzzer target for mc_*_state_deserialize. The first byte picks a checker
 * and where the snapshot comes from: straight from the input (all of it, or
 * all but a correct size, tag and version), or from a state that some updates
 * led to, saved and then damaged. A snapshot that is rejected has to leave the
 * output alone. One that loads has to save to the same bytes and must not be
 * more lenient than the checker could have been. The rest of the input then
 * drives the checker, with its invariants checked after every call, and at the
 * end the state has to be savable again.
 */
#include "fuzz_common.h"

#define MAX_SIZE MC_RATE_STATE_SERIALIZED_MAX
#define MAX_OPS 4096

/* First byte: bits 0-1 pick the checker, the others the variant. */
enum { CLOCK, MOVE, RATE, RATE_WINDOW };
#define FROM_INPUT 4u    /* the snapshot is not a damaged one but input bytes */
#define FUZZ_CONFIG 8u   /* some config fields too; defaults if invalid */
#define GROUND_HOOK 16u
#define SEGMENT_HOOK 32u
#define RAW_HEADER 64u   /* with FROM_INPUT: also size, tag and version */

/* What to damage is decoded from a fixed place at the start of the input, so
   that the fuzzer can change it without also changing the updates. */
#define DAMAGE_BYTES 64
typedef struct input {
    uint8_t setup;
    reader damage, ops;
} input;

/* Counters are limited to 2^53. A state loaded just below that can't be saved
   any more once a counter passes it. */
#define COUNTER_LOW(n) ((n) < (uint64_t)1 << 52)

/* Up to 8 changes after the header: bit flips, other bytes, and other values
   for whole doubles (they start at offset 2 or 6, modulo 8). */
static void damage(reader *r, uint8_t *buf, size_t n)
{
    int k = 1 + rd_u8(r) % 8;
    while (k-- > 0 && r->n > 0) {
        const uint8_t mode = rd_u8(r);
        const size_t at = 2 + (((size_t)rd_u8(r) << 8) | rd_u8(r)) % (n - 2);
        if (mode & 1u) {
            const size_t field = (at & ~(size_t)7) + ((mode & 2u) ? 2u : 6u);
            uint64_t bits = 0;
            double d;
            int i;
            if (field + 8 > n) continue;
            for (i = 0; i < 8; i++) bits |= (uint64_t)buf[field + (size_t)i] << (8 * i);
            memcpy(&d, &bits, sizeof d);
            d = rd_val(r, d, 1.0 / 1024.0);
            memcpy(&bits, &d, sizeof bits);
            for (i = 0; i < 8; i++) buf[field + (size_t)i] = (uint8_t)(bits >> (8 * i));
        } else if (mode & 2u) {
            buf[at] ^= (uint8_t)(1u << (mode >> 5));
        } else {
            buf[at] = rd_u8(r);
        }
    }
}

/* The snapshot to load, in a heap block of exactly its size so that ASan sees
   reads past the end. With FROM_INPUT, saved is that of a new state. */
static uint8_t *snapshot(input *in, const uint8_t *saved, size_t saved_size, size_t *size)
{
    reader *r = &in->ops;
    const int from_input = (in->setup & FROM_INPUT) != 0, raw_header = (in->setup & RAW_HEADER) != 0;
    uint8_t *buf;
    size_t i, n = saved_size;
    if (from_input && raw_header)
        n = (((size_t)rd_u8(r) << 8) | rd_u8(r)) % (MAX_SIZE + 9);
    else if (from_input && (in->setup & 3u) == RATE_WINDOW)
        n += 8 * (size_t)(rd_u8(r) % (MC_RATE_HISTORY + 1));
    buf = (uint8_t *)malloc(n ? n : 1u);
    if (!buf) abort();
    if (from_input) {
        for (i = 0; i < n; i++) buf[i] = i < 2 && !raw_header ? saved[i] : rd_u8(r);
    } else {
        memcpy(buf, saved, n);
        damage(&in->damage, buf, n);
    }
    *size = n;
    return buf;
}

/* ---------------------------------------------------------------------- */

static void check_clock(const mc_clock_state *s, const mc_clock_config *cfg)
{
    require(s->credit >= -cfg->credit_cap && s->credit <= cfg->credit_cap);
    require(fabs(s->last_client) <= cfg->max_time && fabs(s->last_server) <= cfg->max_time);
    require(isfinite(s->rate) && isfinite(mc_clock_score(s, cfg)));
}

static void clock_ops(reader *r, const mc_clock_config *cfg, mc_clock_state *st, int ops)
{
    double client = st->last_client, server = st->last_server;
    while (r->n > 0 && ops-- > 0) {
        const uint8_t op = rd_u8(r);
        client = rd_val(r, client, 1.0 / 1024.0);
        server = rd_val(r, server, 1.0 / 1024.0);
        if ((op & 15u) == 0) {
            (void)mc_clock_resync(st, cfg, client, server);
        } else {
            mc_result res;
            mc_verdict v = mc_clock_update(st, cfg, client, server, &res);
            check_result(&res, v);
        }
        check_clock(st, cfg);
    }
}

/* The most credit the checker leaves a client that is at last_client at
   last_server: a full bucket when the rate window started, all client time
   claimed at once, and the server time passing after that. */
static void check_clock_credit(const mc_clock_state *s, const mc_clock_config *cfg)
{
    mc_clock_state best;
    if (!s->initialized) return;
    mc_clock_init(&best, cfg);
    mc_clock_update(&best, cfg, s->win_client, s->win_server, NULL);
    mc_clock_update(&best, cfg, s->last_client, s->win_server, NULL);
    mc_clock_update(&best, cfg, s->last_client, s->last_server, NULL);
    require(best.invalid == 0);
    require(s->credit <= best.credit + 1e-5 * (cfg->credit_cap + cfg->rate_window));
}

static void fuzz_clock(input *in)
{
    reader *r = &in->ops;
    const uint8_t setup = in->setup;
    mc_clock_config cfg;
    mc_clock_state st, before;
    uint8_t saved[MAX_SIZE], *buf;
    size_t size;

    mc_clock_config_default(&cfg);
    if (setup & FUZZ_CONFIG) {
        mc_clock_config c = cfg;
        c.credit_cap = rd_raw(r);
        c.drift_tolerance = rd_raw(r);
        c.rate_window = rd_raw(r);
        if (mc_clock_config_validate(&c) == 0) cfg = c;
    }
    mc_clock_init(&st, &cfg);
    if (!(setup & FROM_INPUT)) clock_ops(r, &cfg, &st, rd_u8(r) % 64);
    require(mc_clock_state_serialize(&st, &cfg, saved, sizeof saved) == 0);
    buf = snapshot(in, saved, mc_clock_state_serialized_size(&st), &size);

    memset(&before, 0xa5, sizeof before);
    memcpy(&st, &before, sizeof st);
    if (mc_clock_state_deserialize(&st, &cfg, buf, size) != 0) {
        require(memcmp(&st, &before, sizeof st) == 0);
        free(buf);
        return;
    }
    require(mc_clock_state_serialized_size(&st) == size);
    require(mc_clock_state_serialize(&st, &cfg, saved, size) == 0 && memcmp(saved, buf, size) == 0);
    free(buf);
    check_clock(&st, &cfg);
    check_clock_credit(&st, &cfg);
    clock_ops(r, &cfg, &st, MAX_OPS);
    if (COUNTER_LOW(st.packets) && COUNTER_LOW(st.invalid) && COUNTER_LOW(st.stale) &&
        COUNTER_LOW(st.resyncs))
        hand_over_clock(&st, &cfg);
}

/* ---------------------------------------------------------------------- */

static double fz_ground(void *user, const double pos[3])
{
    reader *r = (reader *)user;
    switch (rd_u8(r) & 3u) {
    case 0: return pos[2];
    case 1: return -1.0;
    case 2: return 0.0;
    default: return rd_raw(r);
    }
}

static int fz_blocked(void *user, const double from[3], const double to[3])
{
    require(isfinite(from[0]) && isfinite(to[0]));
    return rd_u8((reader *)user) & 1;
}

static void check_move(const mc_move_state *s, const mc_move_config *cfg)
{
    const double max_debt = 2.0 * cfg->budget;
    int k;
    require(s->speed_debt >= 0.0 && s->speed_debt <= max_debt);
    require(s->vertical_debt >= 0.0 && s->vertical_debt <= max_debt);
    require(s->penalty_debt >= 0.0 && s->penalty_debt <= max_debt);
    require(isfinite(s->last_vel[0]) && isfinite(s->last_vel[1]) && isfinite(s->ground_height));
    require(isfinite(s->air_time) && isfinite(s->rise_excess));
    require(fabs(s->last_client) <= cfg->max_time && fabs(s->last_server) <= cfg->max_time);
    require(s->cur_state < cfg->state_count && s->prev_state < cfg->state_count);
    require(s->state_change_time <= s->last_client); /* the grace window ends in time */
    for (k = 0; k < 3; k++) require(fabs(s->last_pos[k]) <= cfg->max_coord);
    require(isfinite(mc_move_score(s, cfg)));
}

static void move_ops(reader *r, const mc_move_config *cfg, mc_move_state *st, int ops)
{
    mc_move_sample s;
    memset(&s, 0, sizeof s);
    s.client_time = st->last_client;
    s.server_time = st->last_server;
    memcpy(s.pos, st->last_pos, sizeof s.pos);
    while (r->n > 0 && ops-- > 0) {
        const uint8_t op = rd_u8(r);
        mc_result res;
        mc_verdict v;
        int k;
        for (k = 0; k < 3; k++)
            if (op & (1u << k)) s.pos[k] = rd_val(r, s.pos[k], 1.0 / 256.0);
        if ((op & 0xf0u) == 0xf0u) {
            mc_move_set_position(st, cfg, s.pos);
            check_move(st, cfg);
            continue;
        }
        s.client_time = rd_val(r, s.client_time, 1.0 / 1024.0);
        s.server_time = rd_val(r, s.server_time, 1.0 / 1024.0);
        s.state = (op >> 3) & 3u; /* may be out of range */
        s.flags = (op & 0xe0u) == 0x40u ? MC_SAMPLE_TELEPORT_OK : 0u;
        s.extra_allowance = (op & 0xe0u) == 0x20u ? rd_raw(r) : 0.0;
        v = mc_move_update(st, cfg, &s, &res);
        check_result(&res, v);
        check_move(st, cfg);
    }
}

static void fuzz_move(input *in)
{
    reader *r = &in->ops;
    const uint8_t setup = in->setup;
    mc_move_config cfg;
    mc_move_state st, before;
    uint8_t saved[MAX_SIZE], *buf;
    size_t size;

    mc_move_config_default(&cfg);
    cfg.state_count = 3;
    cfg.states[0].max_accel = 30.0;
    cfg.states[1] = cfg.states[0];
    cfg.states[1].max_speed = 9.0;
    cfg.states[2] = cfg.states[0];
    cfg.states[2].flags = MC_STATE_ALLOW_FLIGHT;
    if (setup & FUZZ_CONFIG) {
        mc_move_config c = cfg;
        c.budget = rd_raw(r);
        c.max_coord = rd_raw(r);
        c.max_air_time = rd_raw(r);
        c.up_axis = rd_u8(r) % 4u;
        if (mc_move_config_validate(&c) == 0) cfg = c;
    }
    if (setup & GROUND_HOOK) cfg.hooks.ground_distance = fz_ground;
    if (setup & SEGMENT_HOOK) cfg.hooks.segment_blocked = fz_blocked;
    cfg.hooks.user = r;
    mc_move_init(&st, &cfg);
    if (!(setup & FROM_INPUT)) move_ops(r, &cfg, &st, rd_u8(r) % 64);
    require(mc_move_state_serialize(&st, &cfg, saved, sizeof saved) == 0);
    buf = snapshot(in, saved, mc_move_state_serialized_size(&st), &size);

    memset(&before, 0xa5, sizeof before);
    memcpy(&st, &before, sizeof st);
    if (mc_move_state_deserialize(&st, &cfg, buf, size) != 0) {
        require(memcmp(&st, &before, sizeof st) == 0);
        free(buf);
        return;
    }
    require(mc_move_state_serialized_size(&st) == size);
    require(mc_move_state_serialize(&st, &cfg, saved, size) == 0 && memcmp(saved, buf, size) == 0);
    free(buf);
    check_move(&st, &cfg);
    move_ops(r, &cfg, &st, MAX_OPS);
    if (COUNTER_LOW(st.samples) && COUNTER_LOW(st.invalid) && COUNTER_LOW(st.stale) &&
        COUNTER_LOW(st.teleports))
        hand_over_move(&st, &cfg);
}

/* ---------------------------------------------------------------------- */

/* What the loaded state remembers and everything it accepted afterwards. */
static double g_times[MC_RATE_HISTORY + MAX_OPS];
static size_t g_n_times;

static void check_rate(const mc_rate_state *s, const mc_rate_config *cfg)
{
    require(s->debt >= 0.0 && s->debt <= 2.0 * cfg->budget && isfinite(mc_rate_score(s, cfg)));
    require(fabs(s->last_time) <= cfg->max_time);
    require(isfinite(s->tat) && s->tat >= s->last_time); /* never in the past */
    if (s->recent_count > 0) check_rate_window(s, cfg);
}

/* Someone who waits min_interval is accepted (the margin is for rounding). */
static void check_rate_honest(const mc_rate_state *s, const mc_rate_config *cfg)
{
    const double t = s->last_time + cfg->min_interval +
                     1e-14 * (cfg->max_time + cfg->tolerance + cfg->min_interval);
    mc_rate_state copy = *s;
    mc_result res;
    if (!s->initialized || t > cfg->max_time) return;
    mc_rate_update(&copy, cfg, t, &res);
    require(res.reasons == 0);
}

/* One byte per action: spaced around min_interval, some of them late. */
static void rate_ops(reader *r, const mc_rate_config *cfg, mc_rate_state *st, int ops)
{
    double t = st->last_time;
    while (r->n > 0 && ops-- > 0) {
        const uint8_t b = rd_u8(r);
        double at;
        mc_result res;
        mc_verdict v;
        if (b == 0xffu) {
            at = rd_raw(r);
        } else {
            t += cfg->min_interval * (double)(b >> 2) / 16.0;
            at = (b & 3u) ? t : t - cfg->min_interval * (double)(rd_u8(r) % 32u) / 4.0;
        }
        v = mc_rate_update(st, cfg, at, &res);
        check_result(&res, v);
        check_rate(st, cfg);
        if (res.reasons == 0) g_times[g_n_times++] = at;
        if (t < st->last_time) t = st->last_time;
    }
}

static void fuzz_rate(input *in, double window)
{
    reader *r = &in->ops;
    const uint8_t setup = in->setup;
    mc_rate_config cfg;
    mc_rate_state st, before;
    uint8_t saved[MAX_SIZE], *buf;
    double tat;
    size_t size, i;

    mc_rate_config_default(&cfg);
    if (setup & FUZZ_CONFIG) {
        mc_rate_config c = cfg;
        c.min_interval = rd_raw(r);
        c.tolerance = rd_raw(r);
        c.budget = rd_raw(r);
        if (mc_rate_config_validate(&c) == 0) cfg = c;
    }
    cfg.reorder_window = window;
    mc_rate_init(&st, &cfg);
    g_n_times = 0;
    if (!(setup & FROM_INPUT)) rate_ops(r, &cfg, &st, rd_u8(r) % 64);
    require(mc_rate_state_serialize(&st, &cfg, saved, sizeof saved) == 0);
    buf = snapshot(in, saved, mc_rate_state_serialized_size(&st), &size);

    memset(&before, 0xa5, sizeof before);
    memcpy(&st, &before, sizeof st);
    if (mc_rate_state_deserialize(&st, &cfg, buf, size) != 0) {
        require(memcmp(&st, &before, sizeof st) == 0);
        free(buf);
        return;
    }
    require(mc_rate_state_serialized_size(&st) == size);
    require(mc_rate_state_serialize(&st, &cfg, saved, size) == 0 && memcmp(saved, buf, size) == 0);
    free(buf);

    check_rate(&st, &cfg);
    check_rate_honest(&st, &cfg);
    memcpy(g_times, st.recent, st.recent_count * sizeof st.recent[0]);
    g_n_times = st.recent_count;
    tat = !st.initialized ? -DBL_MAX : (st.recent_count ? st.recent_tat : st.tat);
    rate_ops(r, &cfg, &st, MAX_OPS);

    /* However it was damaged: what it remembers and what it accepted since,
       sorted, conform to the rate and lead to its tat. */
    qsort(g_times, g_n_times, sizeof g_times[0], cmp_double);
    for (i = 0; i < g_n_times; i++) {
        require(!(g_times[i] < tat - cfg.tolerance));
        tat = (g_times[i] > tat ? g_times[i] : tat) + cfg.min_interval;
    }
    require(!st.initialized || tat == st.tat);
    if (COUNTER_LOW(st.events) && COUNTER_LOW(st.invalid)) hand_over_rate(&st, &cfg);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    input in;
    in.ops.p = data;
    in.ops.n = size;
    in.setup = rd_u8(&in.ops);
    in.damage = in.ops;
    if (!(in.setup & FROM_INPUT)) {
        if (in.damage.n > DAMAGE_BYTES) in.damage.n = DAMAGE_BYTES;
        in.ops.p += in.damage.n;
        in.ops.n -= in.damage.n;
    }
    switch (in.setup & 3u) {
    case CLOCK: fuzz_clock(&in); break;
    case MOVE: fuzz_move(&in); break;
    case RATE: fuzz_rate(&in, 0.0); break;
    default: fuzz_rate(&in, 0.5); break;
    }
    return 0;
}
