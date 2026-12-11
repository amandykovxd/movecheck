/* SPDX-License-Identifier: MIT
 *
 * Action cadence validation with the Generic Cell Rate Algorithm (virtual
 * scheduling form) plus a leaky debt bucket for the verdict.
 */
#include "mc_internal.h"

#include <string.h>

void mc_rate_config_default(mc_rate_config *cfg)
{
    if (!cfg) return;
    cfg->min_interval = 0.1;
    cfg->tolerance = 0.02;
    cfg->budget = 3.0;
    cfg->budget_recovery = 0.2;
    cfg->suspect_score = 0.5;
    cfg->max_time = 1e9;
}

int mc_rate_config_validate(const mc_rate_config *cfg)
{
    if (!cfg) return -1;
    if (!mc_finite(cfg->min_interval) || cfg->min_interval <= 0.0 || cfg->min_interval > 1e6) return -1;
    if (!mc_finite(cfg->tolerance) || cfg->tolerance < 0.0 || cfg->tolerance > 1e6) return -1;
    if (!mc_finite(cfg->budget) || cfg->budget <= 0.0 || cfg->budget > 1e9) return -1;
    if (!mc_finite(cfg->budget_recovery) || cfg->budget_recovery < 0.0 || cfg->budget_recovery > 1e9) return -1;
    if (!mc_finite(cfg->suspect_score) || cfg->suspect_score <= 0.0 || cfg->suspect_score > 1.0) return -1;
    if (!mc_finite(cfg->max_time) || cfg->max_time <= 0.0 || cfg->max_time > 1e12) return -1;
    return 0;
}

void mc_rate_init(mc_rate_state *st, const mc_rate_config *cfg)
{
    (void)cfg;
    if (!st) return;
    memset(st, 0, sizeof *st);
}

static double rate_score(const mc_rate_state *st, const mc_rate_config *cfg)
{
    return mc_clamp01(st->debt / cfg->budget);
}

double mc_rate_score(const mc_rate_state *st, const mc_rate_config *cfg)
{
    if (!st || !cfg) return 0.0;
    return rate_score(st, cfg);
}

mc_verdict mc_rate_update(mc_rate_state *st, const mc_rate_config *cfg,
                          double t, mc_result *out)
{
    uint32_t reasons = 0;
    double score;

    if (!st || !cfg) return mc_emit(out, MC_VERDICT_SUSPECT, MC_REASON_INVALID_INPUT, 0.0);

    if (!mc_in_range(t, cfg->max_time)) {
        st->invalid++;
        st->reasons_seen |= MC_REASON_INVALID_INPUT;
        score = rate_score(st, cfg);
        return mc_emit(out,
                       mc_verdict_max(mc_verdict_from_score(score, cfg->suspect_score),
                                      MC_VERDICT_SUSPECT),
                       MC_REASON_INVALID_INPUT, score);
    }

    st->events++;
    if (!st->initialized) {
        st->initialized = 1;
        st->tat = t + cfg->min_interval;
        st->last_time = t;
        return mc_emit(out, MC_VERDICT_OK, 0, 0.0);
    }

    if (t < st->last_time) {
        /* Reordered action (older than one already processed). It is
           rejected (the caller should not apply it) but not charged: a
           client gains nothing from it. Equal times go through the normal
           check; de-duplicate retransmitted actions by sequence number
           before calling. */
        st->rejected++;
        st->reasons_seen |= MC_REASON_STALE;
        score = rate_score(st, cfg);
        return mc_emit(out, mc_verdict_from_score(score, cfg->suspect_score),
                       MC_REASON_STALE, score);
    }

    st->debt = mc_max(0.0, st->debt - cfg->budget_recovery * (t - st->last_time));
    st->last_time = t;

    if (t < st->tat - cfg->tolerance) {
        st->rejected++;
        st->debt = mc_min(st->debt + 1.0, 2.0 * cfg->budget);
        reasons |= MC_REASON_RATE;
    } else {
        st->tat = mc_max(t, st->tat) + cfg->min_interval;
    }

    st->reasons_seen |= reasons;
    score = rate_score(st, cfg);
    return mc_emit(out, mc_verdict_from_score(score, cfg->suspect_score), reasons, score);
}
