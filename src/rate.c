/* SPDX-License-Identifier: MIT
 *
 * Action cadence validation with the Generic Cell Rate Algorithm (virtual
 * scheduling form) plus a leaky debt bucket for the verdict.
 *
 * Optional reorder window: the state remembers the times of the last
 * MC_RATE_HISTORY accepted actions (recent[], ascending) and the tat the
 * algorithm had before the oldest of them (recent_tat). Replaying the
 * algorithm from recent_tat over recent[] reproduces tat exactly, so an
 * action that arrives late can be checked by replaying with it inserted.
 * Everything older than recent[0] is summarized by recent_tat, and nothing
 * is inserted before recent[0] once an older entry has been forgotten, so
 * the check is exact: an action is accepted only if all accepted actions,
 * sorted by time, conform.
 */
#include "mc_internal.h"

#include <float.h>
#include <string.h>

/* recent_tat while recent[] still holds every accepted action. It puts no
   constraint on what follows: max(t, -DBL_MAX) == t and t >= -DBL_MAX - tol. */
#define NOTHING_FORGOTTEN (-DBL_MAX)

void mc_rate_config_default(mc_rate_config *cfg)
{
    if (!cfg) return;
    cfg->min_interval = 0.1;
    cfg->tolerance = 0.02;
    cfg->budget = 3.0;
    cfg->budget_recovery = 0.2;
    cfg->suspect_score = 0.5;
    cfg->max_time = 1e9;
    cfg->reorder_window = 0.0;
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
    if (!mc_finite(cfg->reorder_window) || cfg->reorder_window < 0.0 || cfg->reorder_window > 1e6) return -1;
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

static mc_verdict rate_emit(mc_rate_state *st, const mc_rate_config *cfg, uint32_t reasons,
                            mc_result *out)
{
    double score;
    st->reasons_seen |= reasons;
    score = rate_score(st, cfg);
    return mc_emit(out, mc_verdict_from_score(score, cfg->suspect_score), reasons, score);
}

/* A nonconforming action: rejected, does not advance tat, adds 1 to debt. */
static void rate_charge(mc_rate_state *st, const mc_rate_config *cfg)
{
    st->rejected++;
    st->debt = mc_min(st->debt + 1.0, 2.0 * cfg->budget);
}

/* Remembers an accepted action at index pos of recent[]. A full history
   forgets its oldest entry, which may be t itself, by folding it into
   recent_tat. */
static void recent_insert(mc_rate_state *st, const mc_rate_config *cfg, uint32_t pos, double t)
{
    uint32_t n = st->recent_count;
    if (n < MC_RATE_HISTORY) {
        memmove(&st->recent[pos + 1], &st->recent[pos], (n - pos) * sizeof st->recent[0]);
        st->recent[pos] = t;
        st->recent_count = n + 1;
    } else if (pos == 0) {
        st->recent_tat = mc_max(t, st->recent_tat) + cfg->min_interval;
    } else {
        st->recent_tat = mc_max(st->recent[0], st->recent_tat) + cfg->min_interval;
        memmove(&st->recent[0], &st->recent[1], (pos - 1) * sizeof st->recent[0]);
        st->recent[pos - 1] = t;
    }
}

/* An action older than the newest one seen, with the reorder window on. */
static mc_verdict rate_reordered(mc_rate_state *st, const mc_rate_config *cfg, double t,
                                 mc_result *out)
{
    const uint32_t n = st->recent_count;
    uint32_t i, pos;
    double tat;

    /* Stale, as without the window (rejected, no debt): beyond the window,
       a repeat of a remembered time, or older than every remembered action
       once an older one has been forgotten (only a summary of it is left). */
    if (n == 0 || t < st->last_time - cfg->reorder_window) {
        st->rejected++;
        return rate_emit(st, cfg, MC_REASON_STALE, out);
    }
    pos = 0;
    while (pos < n && st->recent[pos] < t) pos++;
    if ((pos < n && st->recent[pos] == t) || (pos == 0 && st->recent_tat != NOTHING_FORGOTTEN)) {
        st->rejected++;
        return rate_emit(st, cfg, MC_REASON_STALE, out);
    }

    /* Replay with t inserted at pos. Entries before pos conformed already
       and their tats do not change; t and every later entry must conform. */
    tat = st->recent_tat;
    for (i = 0; i < pos; i++) tat = mc_max(st->recent[i], tat) + cfg->min_interval;
    for (i = pos; i <= n; i++) {
        const double a = i == pos ? t : st->recent[i - 1];
        if (a < tat - cfg->tolerance) {
            rate_charge(st, cfg);
            return rate_emit(st, cfg, MC_REASON_RATE, out);
        }
        tat = mc_max(a, tat) + cfg->min_interval;
    }

    recent_insert(st, cfg, pos, t);
    st->tat = tat;
    st->reordered++;
    return rate_emit(st, cfg, 0, out);
}

mc_verdict mc_rate_update(mc_rate_state *st, const mc_rate_config *cfg,
                          double t, mc_result *out)
{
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
        if (cfg->reorder_window > 0.0) {
            st->recent[0] = t;
            st->recent_tat = NOTHING_FORGOTTEN;
            st->recent_count = 1;
        }
        return mc_emit(out, MC_VERDICT_OK, 0, 0.0);
    }

    if (t < st->last_time) {
        if (cfg->reorder_window > 0.0) return rate_reordered(st, cfg, t, out);
        /* Reordered action (older than one already processed). It is
           rejected (the caller should not apply it) but not charged: a
           client gains nothing from it. Equal times go through the normal
           check; de-duplicate retransmitted actions by sequence number
           before calling. */
        st->rejected++;
        return rate_emit(st, cfg, MC_REASON_STALE, out);
    }

    st->debt = mc_max(0.0, st->debt - cfg->budget_recovery * (t - st->last_time));
    st->last_time = t;

    if (t < st->tat - cfg->tolerance) {
        rate_charge(st, cfg);
        return rate_emit(st, cfg, MC_REASON_RATE, out);
    }
    if (cfg->reorder_window > 0.0) {
        /* Empty if the window was off for earlier actions: start from here. */
        if (st->recent_count == 0) st->recent_tat = st->tat;
        recent_insert(st, cfg, st->recent_count, t);
    } else {
        /* Forget the history if the window was on before, so that turning
           it on again cannot check against outdated entries. */
        st->recent_count = 0;
    }
    st->tat = mc_max(t, st->tat) + cfg->min_interval;
    return rate_emit(st, cfg, 0, out);
}

/* Snapshots. */

#define RATE_TAG 0x52 /* 'R' */
#define RATE_LAYOUT 1
#define RATE_FIXED_SIZE (MC_RATE_STATE_SERIALIZED_MAX - 8 * MC_RATE_HISTORY)

/* Nonzero if a checker running cfg can be in state s. Every condition here
   is one that the functions above maintain. */
static int rate_state_valid(const mc_rate_state *s, const mc_rate_config *cfg)
{
    const uint32_t seen = s->reasons_seen;
    const uint32_t rejects = MC_REASON_STALE | MC_REASON_RATE;
    const uint32_t n = s->recent_count;
    uint64_t accepted;
    double latest, newest, tat;
    uint32_t i;
    int too_early;

    if (s->initialized > 1 || n > MC_RATE_HISTORY || (seen & ~(rejects | MC_REASON_INVALID_INPUT)))
        return 0;
    if (!mc_counter_matches(s->invalid, seen, MC_REASON_INVALID_INPUT) ||
        !mc_counter_matches(s->rejected, seen, rejects) || s->events > MC_COUNTER_MAX)
        return 0;

    if (!s->initialized) /* only invalid input so far, the rest is still 0 */
        return ((seen & ~MC_REASON_INVALID_INPUT) | s->events | s->reordered | n |
                mc_f64_bits(s->tat) | mc_f64_bits(s->debt) | mc_f64_bits(s->last_time)) == 0;

    /* The first action is accepted, and not a late one. */
    if (s->rejected >= s->events) return 0;
    accepted = s->events - s->rejected;
    if (s->reordered >= accepted) return 0;

    /* A rejected action adds at most 1 to debt. */
    if (!mc_between(s->debt, 0.0, 2.0 * cfg->budget) || s->debt > (double)s->rejected) return 0;
    if (s->debt > 0.0 && !(seen & MC_REASON_RATE)) return 0;

    /* The action at last_time was either accepted, which put tat at least
       min_interval after it, or rejected for coming too early for tat. */
    if (!mc_in_range(s->last_time, cfg->max_time)) return 0;
    too_early = s->last_time < s->tat - cfg->tolerance;
    if (!too_early && !(s->tat >= s->last_time + cfg->min_interval)) return 0;
    /* An accepted action puts tat at most tolerance + min_interval after it.
       The margin covers the rounding of that. */
    latest = s->last_time + cfg->tolerance + cfg->min_interval;
    latest += 8.0 * DBL_EPSILON * (cfg->max_time + cfg->tolerance + cfg->min_interval);
    if (!(s->tat <= latest)) return 0;
    if (n == 0) return 1;

    /* The history is what the top of this file says it is: replaying it
       accepts every action and ends at tat. */
    newest = s->recent[n - 1];
    if (!(newest == s->last_time || (newest < s->last_time && too_early))) return 0;
    if (s->recent_tat == NOTHING_FORGOTTEN) {
        if (accepted != n) return 0;
    } else if (accepted <= n || !(s->recent_tat >= -cfg->max_time)) {
        return 0;
    }
    tat = s->recent_tat;
    for (i = 0; i < n; i++) {
        const double t = s->recent[i];
        if (!mc_in_range(t, cfg->max_time) || (i > 0 && t < s->recent[i - 1])) return 0;
        if (t < tat - cfg->tolerance) return 0;
        tat = mc_max(t, tat) + cfg->min_interval;
    }
    return tat == s->tat;
}

/* All fields but recent[], whose length is in recent_count. */
static void rate_layout(mc_snapshot *b, mc_rate_state *s, uint32_t *window_on)
{
    mc_snapshot_u32(b, window_on);
    mc_snapshot_f64(b, &s->tat);
    mc_snapshot_f64(b, &s->debt);
    mc_snapshot_f64(b, &s->last_time);
    mc_snapshot_u32(b, &s->initialized);
    mc_snapshot_u32(b, &s->reasons_seen);
    mc_snapshot_u64(b, &s->events);
    mc_snapshot_u64(b, &s->rejected);
    mc_snapshot_u64(b, &s->invalid);
    mc_snapshot_u64(b, &s->reordered);
    mc_snapshot_u32(b, &s->recent_count);
    mc_snapshot_f64(b, &s->recent_tat);
}

size_t mc_rate_state_serialized_size(const mc_rate_state *st)
{
    if (!st || st->recent_count > MC_RATE_HISTORY) return 0;
    return RATE_FIXED_SIZE + 8 * (size_t)st->recent_count;
}

int mc_rate_state_serialize(const mc_rate_state *st, const mc_rate_config *cfg,
                            uint8_t *buf, size_t size)
{
    mc_rate_state s;
    mc_snapshot b;
    uint32_t window_on, i;

    if (!st || !buf || mc_rate_config_validate(cfg) != 0 || !rate_state_valid(st, cfg)) return -1;
    if (size < mc_rate_state_serialized_size(st)) return -1;

    s = *st;
    if (s.recent_count == 0) s.recent_tat = 0.0; /* unused, may be left over */
    window_on = cfg->reorder_window > 0.0;
    buf[0] = RATE_TAG;
    buf[1] = RATE_LAYOUT;
    b.out = buf + 2;
    b.in = NULL;
    rate_layout(&b, &s, &window_on);
    for (i = 0; i < s.recent_count; i++) mc_snapshot_f64(&b, &s.recent[i]);
    return 0;
}

int mc_rate_state_deserialize(mc_rate_state *st, const mc_rate_config *cfg,
                              const uint8_t *buf, size_t size)
{
    mc_rate_state s;
    mc_snapshot b;
    uint32_t window_on, i;

    if (!st || !buf || size < RATE_FIXED_SIZE) return -1;
    if (buf[0] != RATE_TAG || buf[1] != RATE_LAYOUT) return -1;
    if (mc_rate_config_validate(cfg) != 0) return -1;

    memset(&s, 0, sizeof s);
    b.out = NULL;
    b.in = buf + 2;
    rate_layout(&b, &s, &window_on);
    if (size != mc_rate_state_serialized_size(&s)) return -1; /* 0 if recent_count is too large */
    for (i = 0; i < s.recent_count; i++) mc_snapshot_f64(&b, &s.recent[i]);

    /* With the window on, the history has been kept all along; with it off,
       there is none. A state can't switch between the two by being loaded. */
    if (window_on != (cfg->reorder_window > 0.0 ? 1u : 0u)) return -1;
    if (s.recent_count == 0 && mc_f64_bits(s.recent_tat) != 0) return -1;
    if (!rate_state_valid(&s, cfg)) return -1;
    *st = s;
    return 0;
}
