/* SPDX-License-Identifier: MIT
 *
 * Speedhack / clock-drift detection with a bounded "time credit" bucket.
 * The model and the false-positive bound are summarized in the README.
 */
#include "mc_internal.h"

#include <string.h>

void mc_clock_config_default(mc_clock_config *cfg)
{
    if (!cfg) return;
    cfg->credit_cap = 0.5;
    cfg->drift_tolerance = 0.01;
    cfg->suspect_score = 0.5;
    cfg->rate_window = 2.0;
    cfg->rate_smoothing = 0.3;
    cfg->max_time = 1e9;
}

int mc_clock_config_validate(const mc_clock_config *cfg)
{
    if (!cfg) return -1;
    if (!mc_finite(cfg->credit_cap) || cfg->credit_cap < 1e-6 || cfg->credit_cap > 1e6) return -1;
    if (!mc_finite(cfg->drift_tolerance) || cfg->drift_tolerance < 0.0 || cfg->drift_tolerance >= 1.0) return -1;
    if (!mc_finite(cfg->suspect_score) || cfg->suspect_score <= 0.0 || cfg->suspect_score > 1.0) return -1;
    if (!mc_finite(cfg->rate_window) || cfg->rate_window < 1e-3 || cfg->rate_window > 1e6) return -1;
    if (!mc_finite(cfg->rate_smoothing) || cfg->rate_smoothing <= 0.0 || cfg->rate_smoothing > 1.0) return -1;
    if (!mc_finite(cfg->max_time) || cfg->max_time <= 0.0 || cfg->max_time > 1e12) return -1;
    return 0;
}

void mc_clock_init(mc_clock_state *st, const mc_clock_config *cfg)
{
    (void)cfg;
    if (!st) return;
    memset(st, 0, sizeof *st);
}

static double clock_score(const mc_clock_state *st, const mc_clock_config *cfg)
{
    if (!st->initialized) return 0.0;
    /* credit == cap -> 0, credit == 0 -> 1 */
    return mc_clamp01((cfg->credit_cap - st->credit) / cfg->credit_cap);
}

double mc_clock_score(const mc_clock_state *st, const mc_clock_config *cfg)
{
    if (!st || !cfg) return 0.0;
    return clock_score(st, cfg);
}

int mc_clock_resync(mc_clock_state *st, const mc_clock_config *cfg,
                    double client_time, double server_time)
{
    if (!st) return -1;
    if (!cfg || !mc_in_range(client_time, cfg->max_time) ||
        !mc_in_range(server_time, cfg->max_time) ||
        (st->initialized && server_time < st->last_server)) {
        st->invalid++;
        st->reasons_seen |= MC_REASON_INVALID_INPUT;
        return -1;
    }

    st->initialized = 1;
    st->last_server = server_time;
    st->last_client = client_time;
    st->credit = cfg->credit_cap;
    /* Restart the rate window: the correction moved the client clock, so
       a window spanning it would measure the jump, not the clock rate. */
    st->win_server = server_time;
    st->win_client = client_time;
    st->resyncs++;
    return 0;
}

mc_verdict mc_clock_update(mc_clock_state *st, const mc_clock_config *cfg,
                           double client_time, double server_time,
                           mc_result *out)
{
    uint32_t reasons = 0;
    double score;
    mc_verdict v;

    if (!st || !cfg) return mc_emit(out, MC_VERDICT_SUSPECT, MC_REASON_INVALID_INPUT, 0.0);

    if (!mc_in_range(client_time, cfg->max_time) ||
        !mc_in_range(server_time, cfg->max_time) ||
        (st->initialized && server_time < st->last_server)) {
        /* Reject without touching the estimator. A server clock going
           backwards is a caller bug; a non-finite client time never comes
           from an honest client. */
        st->invalid++;
        st->reasons_seen |= MC_REASON_INVALID_INPUT;
        score = clock_score(st, cfg);
        v = mc_verdict_max(mc_verdict_from_score(score, cfg->suspect_score), MC_VERDICT_SUSPECT);
        return mc_emit(out, v, MC_REASON_INVALID_INPUT, score);
    }

    st->packets++;
    if (!st->initialized) {
        st->initialized = 1;
        st->last_server = server_time;
        st->last_client = client_time;
        st->credit = cfg->credit_cap;
        st->win_server = server_time;
        st->win_client = client_time;
        return mc_emit(out, MC_VERDICT_OK, 0, 0.0);
    }

    {
        const double ds = server_time - st->last_server; /* >= 0 */
        double dc = client_time - st->last_client;
        double credit;

        if (dc < 0.0) {
            /* Reordered packet: client time is behind one already seen.
               Credit only moves forward with the newest client time, so the
               sum telescopes and reordering cannot be used to gain credit. */
            reasons |= MC_REASON_STALE;
            st->stale++;
            dc = 0.0;
        } else if (dc == 0.0 && ds == 0.0) {
            reasons |= MC_REASON_STALE; /* exact duplicate */
            st->stale++;
        }

        credit = st->credit + ds * (1.0 + cfg->drift_tolerance) - dc;
        if (dc > ds * (1.0 + cfg->drift_tolerance)) reasons |= MC_REASON_CLOCK_AHEAD;
        credit = mc_min(credit, cfg->credit_cap);
        credit = mc_max(credit, -cfg->credit_cap);
        st->credit = credit;

        st->last_server = server_time;
        if (dc > 0.0) st->last_client = client_time;
    }

    /* Informational clock-rate estimate over windows of >= rate_window
       seconds of server time. Not used for the verdict. */
    {
        const double span = st->last_server - st->win_server;
        if (span >= cfg->rate_window) {
            const double sample = (st->last_client - st->win_client) / span;
            if (!st->has_rate) {
                st->rate = sample;
                st->has_rate = 1;
            } else
                st->rate += cfg->rate_smoothing * (sample - st->rate);
            st->win_server = st->last_server;
            st->win_client = st->last_client;
        }
    }

    score = clock_score(st, cfg);
    v = mc_verdict_from_score(score, cfg->suspect_score);
    /* CLOCK_AHEAD on its own is normal jitter; only report it once the
       bucket is actually below full. */
    if (score <= 0.0) reasons &= ~MC_REASON_CLOCK_AHEAD;
    st->reasons_seen |= reasons;
    return mc_emit(out, v, reasons, score);
}

/* Snapshots. */

#define CLOCK_TAG 0x43 /* 'C' */
#define CLOCK_LAYOUT 1

/* Nonzero if a checker running cfg can be in state s. Every condition here
   is one that the functions above maintain. */
static int clock_state_valid(const mc_clock_state *s, const mc_clock_config *cfg)
{
    const uint32_t seen = s->reasons_seen;
    const uint32_t known = MC_REASON_INVALID_INPUT | MC_REASON_STALE | MC_REASON_CLOCK_AHEAD;
    double allowed, claimed, rounding;

    if (s->initialized > 1 || s->has_rate > 1 || (seen & ~known)) return 0;
    if (!mc_counter_matches(s->invalid, seen, MC_REASON_INVALID_INPUT) ||
        !mc_counter_matches(s->stale, seen, MC_REASON_STALE) ||
        s->packets > MC_COUNTER_MAX || s->resyncs > MC_COUNTER_MAX)
        return 0;

    if (!s->initialized) /* only invalid input so far, the rest is still 0 */
        return ((seen & ~MC_REASON_INVALID_INPUT) | s->has_rate | s->packets | s->resyncs |
                mc_f64_bits(s->last_server) | mc_f64_bits(s->last_client) | mc_f64_bits(s->credit) |
                mc_f64_bits(s->win_server) | mc_f64_bits(s->win_client) | mc_f64_bits(s->rate)) == 0;

    /* The first packet is never stale, unless a resync came before it. */
    if (s->stale + (s->resyncs == 0) > s->packets) return 0;

    if (!mc_in_range(s->last_server, cfg->max_time) || !mc_in_range(s->last_client, cfg->max_time) ||
        !mc_in_range(s->win_server, cfg->max_time) || !mc_in_range(s->win_client, cfg->max_time))
        return 0;
    if (s->win_server > s->last_server || s->win_client > s->last_client) return 0;
    if (s->last_server - s->win_server >= cfg->rate_window) return 0;

    /* A sample is at most 2 * max_time of client time over rate_window. */
    if (s->has_rate) {
        const double max_rate = 2.0 * cfg->max_time / cfg->rate_window;
        if (!mc_between(s->rate, 0.0, max_rate * (1.0 + 1e-9))) return 0;
    } else if (s->rate != 0.0) {
        return 0;
    }

    /* The rate window also limits the credit. Even from a full bucket, the
       client time claimed since the window started has to be missing from
       it, except what the server time gave back and what the floor at
       -credit_cap forgave. The margin covers the rounding of billions of
       packets in one window. */
    allowed = (s->last_server - s->win_server) * (1.0 + cfg->drift_tolerance);
    claimed = s->last_client - s->win_client;
    rounding = 1e-6 * (cfg->credit_cap + cfg->rate_window);
    return mc_in_range(s->credit, cfg->credit_cap) &&
           s->credit <= cfg->credit_cap + allowed - mc_min(claimed, 2.0 * cfg->credit_cap) + rounding;
}

static void clock_layout(mc_snapshot *b, mc_clock_state *s)
{
    mc_snapshot_f64(b, &s->last_server);
    mc_snapshot_f64(b, &s->last_client);
    mc_snapshot_f64(b, &s->credit);
    mc_snapshot_f64(b, &s->win_server);
    mc_snapshot_f64(b, &s->win_client);
    mc_snapshot_f64(b, &s->rate);
    mc_snapshot_u32(b, &s->has_rate);
    mc_snapshot_u32(b, &s->initialized);
    mc_snapshot_u32(b, &s->reasons_seen);
    mc_snapshot_u64(b, &s->packets);
    mc_snapshot_u64(b, &s->invalid);
    mc_snapshot_u64(b, &s->stale);
    mc_snapshot_u64(b, &s->resyncs);
}

size_t mc_clock_state_serialized_size(const mc_clock_state *st)
{
    return st ? MC_CLOCK_STATE_SERIALIZED_SIZE : 0;
}

int mc_clock_state_serialize(const mc_clock_state *st, const mc_clock_config *cfg,
                             uint8_t *buf, size_t size)
{
    mc_clock_state s;
    mc_snapshot b;

    if (!st || !buf || size < MC_CLOCK_STATE_SERIALIZED_SIZE) return -1;
    if (mc_clock_config_validate(cfg) != 0 || !clock_state_valid(st, cfg)) return -1;

    s = *st;
    buf[0] = CLOCK_TAG;
    buf[1] = CLOCK_LAYOUT;
    b.out = buf + 2;
    b.in = NULL;
    clock_layout(&b, &s);
    return 0;
}

int mc_clock_state_deserialize(mc_clock_state *st, const mc_clock_config *cfg,
                               const uint8_t *buf, size_t size)
{
    mc_clock_state s;
    mc_snapshot b;

    if (!st || !buf || size != MC_CLOCK_STATE_SERIALIZED_SIZE) return -1;
    if (buf[0] != CLOCK_TAG || buf[1] != CLOCK_LAYOUT) return -1;
    if (mc_clock_config_validate(cfg) != 0) return -1;

    memset(&s, 0, sizeof s);
    b.out = NULL;
    b.in = buf + 2;
    clock_layout(&b, &s);
    if (!clock_state_valid(&s, cfg)) return -1;
    *st = s;
    return 0;
}
