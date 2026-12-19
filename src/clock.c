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
