/*
 * movecheck - server-side movement and timing validation for multiplayer games.
 *
 * SPDX-License-Identifier: MIT
 *
 * Independent checkers, each with a caller-owned config and state struct:
 *
 *   mc_clock_*  speedhack / clock-drift detection (client time vs server time)
 *   mc_rate_*   action cadence validation (fire rate, ability spam)
 *
 * Properties of every function in this header:
 *   - no heap allocation, no global mutable state, no I/O;
 *   - thread-compatible: distinct state structs may be used from different
 *     threads concurrently; one state struct must not be updated concurrently;
 *   - deterministic: the same inputs and config produce the same outputs.
 *     All arithmetic is IEEE-754 double precision using +, -, *, / and sqrt
 *     only (see docs/design.md, "Numerics");
 *   - total: any input value, including NaN, +/-inf and huge magnitudes, is
 *     handled without crashing and without producing a non-finite score.
 *     Update functions require a config that passed the matching
 *     *_config_validate() call.
 *
 * Units: times are in seconds (double). Positions are in whatever unit the
 * game uses; speeds and distances in the config must use the same unit.
 */
#ifndef MOVECHECK_H
#define MOVECHECK_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MOVECHECK_VERSION_MAJOR 0
#define MOVECHECK_VERSION_MINOR 1
#define MOVECHECK_VERSION_PATCH 0
#define MOVECHECK_VERSION_STRING "0.1.0"

/* Returns MOVECHECK_VERSION_STRING of the compiled library. */
const char *mc_version(void);

/* ------------------------------------------------------------------------ */
/* Common result type                                                       */
/* ------------------------------------------------------------------------ */

typedef enum mc_verdict {
    MC_VERDICT_OK = 0,        /* nothing notable */
    MC_VERDICT_SUSPECT = 1,   /* score >= suspect threshold, or invalid input */
    MC_VERDICT_VIOLATION = 2  /* budget exhausted (score >= 1) or teleport */
} mc_verdict;

/* Reason codes. mc_result.reasons holds the bits raised by one update. */
#define MC_REASON_INVALID_INPUT  (1u << 0)  /* NaN/inf/out-of-range input; state not updated */
#define MC_REASON_STALE          (1u << 1)  /* older than an already-seen sample (reordered/duplicate) */
#define MC_REASON_CLOCK_AHEAD    (1u << 2)  /* client time outran server time; time credit spent */
#define MC_REASON_SPEED          (1u << 3)  /* horizontal displacement above the speed limit */
#define MC_REASON_ACCEL          (1u << 4)  /* velocity changed faster than the accel limit */
#define MC_REASON_TELEPORT       (1u << 5)  /* single-step excess above teleport_distance */
#define MC_REASON_VERTICAL       (1u << 6)  /* rose/fell faster than allowed or rose above jump height */
#define MC_REASON_HOVER          (1u << 7)  /* airborne and not descending for too long (ground hook) */
#define MC_REASON_COLLISION      (1u << 8)  /* moved through blocking geometry (segment hook) */
#define MC_REASON_RATE           (1u << 9)  /* action arrived earlier than the allowed cadence */

typedef struct mc_result {
    mc_verdict verdict;
    uint32_t reasons;  /* MC_REASON_* bits raised by this update */
    double score;      /* budget consumption in [0, 1]; 1 means exhausted */
} mc_result;

/* Name of a single MC_REASON_* bit ("speed", "teleport", ...), or "unknown". */
const char *mc_reason_name(uint32_t reason_bit);
/* "ok", "suspect", "violation" or "unknown". */
const char *mc_verdict_name(mc_verdict verdict);

/* ------------------------------------------------------------------------ */
/* Clock / speedhack detection                                              */
/* ------------------------------------------------------------------------ */
/*
 * Feed one call per client packet that carries a client simulation time
 * (e.g. tick_number * tick_interval), together with the server's monotonic
 * receive time. The checker keeps a "time credit" bucket:
 *
 *   credit += (server_elapsed * (1 + drift_tolerance)) - client_elapsed
 *   credit  = min(credit, credit_cap), floored at -credit_cap
 *
 * An honest client never drives credit below credit_cap - (Dmax - Dmin),
 * where Dmax - Dmin is the spread of one-way delay (jitter + lag spikes) the
 * player experiences, so there are no false positives while that spread
 * stays below credit_cap. A client whose clock runs at rate r > 1 loses
 * credit at (r - 1 - drift_tolerance) seconds per second and is flagged
 * after at most credit_cap / (r - 1 - drift_tolerance) seconds.
 * See docs/design.md for the derivation.
 */

typedef struct mc_clock_config {
    double credit_cap;       /* seconds of client-time lead tolerated. Default 0.5 */
    double drift_tolerance;  /* fractional clock-rate allowance. Default 0.01 (1%) */
    double suspect_score;    /* score at or above which verdict is SUSPECT. Default 0.5 */
    double rate_window;      /* seconds per sample of the rate estimate. Default 2.0 */
    double rate_smoothing;   /* EWMA weight of a new rate sample, (0,1]. Default 0.3 */
    double max_time;         /* |time| above this is invalid input. Default 1e9 */
} mc_clock_config;

typedef struct mc_clock_state {
    double last_server;   /* server time of the last accepted packet */
    double last_client;   /* highest client time seen */
    double credit;        /* seconds, in [-credit_cap, credit_cap] */
    double win_server;    /* rate-estimate window anchor (server time) */
    double win_client;    /* rate-estimate window anchor (client time) */
    double rate;          /* smoothed client/server clock-rate estimate (1.0 = honest) */
    uint32_t has_rate;    /* nonzero once rate holds at least one window */
    uint32_t initialized;
    uint32_t reasons_seen; /* OR of all reasons raised since init */
    uint64_t packets;
    uint64_t invalid;
    uint64_t stale;
} mc_clock_state;

void mc_clock_config_default(mc_clock_config *cfg);
/* Returns 0 if cfg is usable, -1 otherwise. */
int mc_clock_config_validate(const mc_clock_config *cfg);
void mc_clock_init(mc_clock_state *st, const mc_clock_config *cfg);
/* out may be NULL. Returns out->verdict. */
mc_verdict mc_clock_update(mc_clock_state *st, const mc_clock_config *cfg,
                           double client_time, double server_time,
                           mc_result *out);
/* Current score without feeding a packet. */
double mc_clock_score(const mc_clock_state *st, const mc_clock_config *cfg);

/* ------------------------------------------------------------------------ */
/* Action rate limiting                                                     */
/* ------------------------------------------------------------------------ */
/*
 * Generic Cell Rate Algorithm (virtual scheduling form). An action at time t
 * conforms if t >= tat - tolerance, after which tat = max(t, tat) + min_interval.
 * Nonconforming actions do not advance tat, add 1 to debt, and should be
 * rejected by the game. Use one state per (player, weapon/action).
 */

typedef struct mc_rate_config {
    double min_interval;    /* s between actions, e.g. 60.0 / rpm. Default 0.1 */
    double tolerance;       /* s an action may come early. Default 0.02 */
    double budget;          /* nonconforming actions before violation. Default 3 */
    double budget_recovery; /* debt forgiven per second. Default 0.2 */
    double suspect_score;   /* Default 0.5 */
    double max_time;        /* Default 1e9 */
} mc_rate_config;

typedef struct mc_rate_state {
    double tat;        /* theoretical arrival time of the next action */
    double debt;
    double last_time;  /* latest action time seen */
    uint32_t initialized;
    uint32_t reasons_seen;
    uint64_t events;
    uint64_t rejected;
    uint64_t invalid;
} mc_rate_state;

/* Reject the action if any of these bits is set in mc_result.reasons. */
#define MC_RATE_REJECT_MASK (MC_REASON_RATE | MC_REASON_STALE | MC_REASON_INVALID_INPUT)

void mc_rate_config_default(mc_rate_config *cfg);
int mc_rate_config_validate(const mc_rate_config *cfg);
void mc_rate_init(mc_rate_state *st, const mc_rate_config *cfg);
mc_verdict mc_rate_update(mc_rate_state *st, const mc_rate_config *cfg,
                          double time, mc_result *out);
double mc_rate_score(const mc_rate_state *st, const mc_rate_config *cfg);

#ifdef __cplusplus
}
#endif

#endif /* MOVECHECK_H */
