/*
 * movecheck - server-side movement and timing validation for multiplayer games.
 *
 * SPDX-License-Identifier: MIT
 *
 * Three independent checkers, each with a caller-owned config and state struct:
 *
 *   mc_clock_*  speedhack / clock-drift detection (client time vs server time)
 *   mc_move_*   movement validation (speed, acceleration, teleport, vertical,
 *               optional engine collision hooks)
 *   mc_rate_*   action cadence validation (fire rate, ability spam)
 *
 * Properties of every function in this header:
 *   - no heap allocation, no global mutable state, no I/O;
 *   - thread-compatible: distinct state structs may be used from different
 *     threads concurrently; one state struct must not be updated concurrently;
 *   - deterministic: the same inputs and config produce the same outputs.
 *     All arithmetic is IEEE-754 double precision using +, -, *, / and sqrt
 *     only (see README, "Guarantees");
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

#include <stddef.h>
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
 * The derivation is summarized in the README.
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
    uint64_t resyncs;     /* successful mc_clock_resync() calls */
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
/*
 * Re-anchor the checker after the server has forced a time correction on
 * the client (e.g. rewound it to the server's tick). Refills the credit
 * bucket to credit_cap and takes (client_time, server_time) as the new
 * reference point, so the next packets are judged from scratch instead of
 * crawling back from -credit_cap at drift_tolerance seconds per second.
 * Counters, reasons_seen and the rate estimate are kept; resyncs is
 * incremented. Works on an uninitialized state too (it initializes it).
 *
 * Only call it once the client has actually applied the correction, with
 * the times of the first packet sent after it, and drop packets the client
 * sent before the correction. Every resync hands the client a fresh
 * credit_cap, so resyncing on every violation without correcting the client
 * lets a speedhack through; rate-limit resyncs or act on st->resyncs.
 *
 * Returns 0 on success. Returns -1 and changes nothing except the invalid
 * counter if st or cfg is NULL, a time is non-finite or above max_time, or
 * server_time is older than the last accepted server time. client_time may
 * go backwards: that is what a correction usually does.
 */
int mc_clock_resync(mc_clock_state *st, const mc_clock_config *cfg,
                    double client_time, double server_time);

/* ------------------------------------------------------------------------ */
/* Movement validation                                                      */
/* ------------------------------------------------------------------------ */
/*
 * Feed one call per position update, in arrival order. dt is the client
 * time step, clamped to server_elapsed + max_time_skew. Speed checks use a
 * Lindley-style bucket (the same idea as the clock checker):
 *
 *   speed_debt = max(0, speed_debt + |dxy| - max_speed*(1+tol)*dt - extra)
 *
 * so moving below the limit pays back earlier overshoot and per-sample
 * position noise cancels instead of accumulating. Vertical speed works the
 * same way. Acceleration, jump-height, hover and collision checks add
 * non-negative excess to penalty_debt, which leaks at budget_recovery.
 * score = (speed_debt + vertical_debt + penalty_debt) / budget, and a single
 * sample whose speed/vertical overshoot exceeds teleport_distance is an
 * immediate VIOLATION with MC_REASON_TELEPORT.
 *
 * Movement checks trust the client's time step only as far as
 * max_time_skew allows; sustained clock speedhacks are the clock checker's
 * job. Run both.
 */

#define MC_MAX_MOVE_STATES 8

/* mc_move_limits.flags */
#define MC_STATE_ALLOW_FLIGHT (1u << 0)  /* skip jump-height and hover checks */

typedef struct mc_move_limits {
    double max_speed;       /* horizontal speed limit, units/s */
    double max_accel;       /* horizontal acceleration limit, units/s^2; <= 0 disables */
    double max_rise_speed;  /* upward speed limit, units/s */
    double max_fall_speed;  /* downward speed limit, units/s */
    uint32_t flags;         /* MC_STATE_* */
} mc_move_limits;

/*
 * Optional engine hooks. Either pointer may be NULL to disable that check.
 * Hooks are called synchronously from mc_move_update and must not call back
 * into the same mc_move_state.
 */
typedef struct mc_move_hooks {
    /* Nonzero if the straight segment from -> to passes through blocking
       geometry (noclip check). */
    int (*segment_blocked)(void *user, const double from[3], const double to[3]);
    /* Distance from pos down to walkable ground (>= 0), or a negative value
       if there is no ground within the engine's query range. */
    double (*ground_distance)(void *user, const double pos[3]);
    void *user;
} mc_move_hooks;

typedef struct mc_move_config {
    mc_move_limits states[MC_MAX_MOVE_STATES]; /* indexed by mc_move_sample.state */
    uint32_t state_count;      /* number of valid entries in states[]. Default 1 */
    uint32_t up_axis;          /* 0 = X, 1 = Y (Godot/Unity), 2 = Z (Unreal). Default 2 */
    double speed_tolerance;    /* fractional slack on every speed/accel limit. Default 0.05 */
    double position_tolerance; /* absolute slack of the single-sample checks
                                  (acceleration, jump height), units. Default 0.1 */
    double max_time_skew;      /* client dt is clamped to server dt + this, s. Default 0.5 */
    double state_grace;        /* s after a state change during which the more
                                  permissive of old/new limits applies. Default 0.25 */
    double teleport_distance;  /* single-sample excess that is an instant
                                  violation, units. Default 8.0 */
    double budget;             /* excess-displacement budget, units. Default 2.0 */
    double budget_recovery;    /* penalty debt forgiven per second, units/s. Default 0.5 */
    double suspect_score;      /* Default 0.5 */
    double max_jump_height;    /* ground hook: max rise above last ground, units. Default 2.0 */
    double max_air_time;       /* ground hook: s airborne without descending
                                  before HOVER is raised. Default 1.0 */
    double hover_penalty;      /* ground hook: debt added per second of hovering. Default 2.0 */
    double ground_epsilon;     /* ground hook: distance counted as grounded. Default 0.05 */
    double max_coord;          /* |coordinate| above this is invalid. Default 1e7 */
    double max_time;           /* |time| above this is invalid. Default 1e9 */
    mc_move_hooks hooks;       /* Default: all NULL */
} mc_move_config;

/* mc_move_sample.flags */
#define MC_SAMPLE_TELEPORT_OK (1u << 0)  /* server-initiated relocation (respawn,
                                            portal): accept pos, skip checks */

typedef struct mc_move_sample {
    double client_time;     /* client simulation time of this position, s */
    double server_time;     /* server monotonic receive time, s */
    double pos[3];          /* position reported by the client */
    uint32_t state;         /* index into config states[], as the server sees it */
    uint32_t flags;         /* MC_SAMPLE_* */
    double extra_allowance; /* displacement the server itself imparted since the
                               last sample (knockback, moving platform), units */
} mc_move_sample;

typedef struct mc_move_state {
    double last_client;
    double last_server;
    double last_pos[3];
    double last_vel[2];      /* horizontal velocity estimate */
    double speed_debt;       /* horizontal excess displacement owed, units */
    double vertical_debt;    /* vertical excess displacement owed, units */
    double penalty_debt;     /* accel/jump/hover/collision excess, units; leaks */
    double ground_height;    /* up-coordinate when last grounded */
    double air_time;         /* s airborne while not descending */
    double rise_excess;      /* highest jump-height excess counted this airtime */
    double state_change_time;
    uint32_t cur_state;
    uint32_t prev_state;
    uint32_t has_vel;
    uint32_t initialized;
    uint32_t reasons_seen;
    uint64_t samples;
    uint64_t invalid;
    uint64_t stale;
    uint64_t teleports;
} mc_move_state;

/* Default config: one state (index 0) with walk-like limits
   (6 u/s, accel disabled, rise 10 u/s, fall 60 u/s). */
void mc_move_config_default(mc_move_config *cfg);
int mc_move_config_validate(const mc_move_config *cfg);
void mc_move_init(mc_move_state *st, const mc_move_config *cfg);
mc_verdict mc_move_update(mc_move_state *st, const mc_move_config *cfg,
                          const mc_move_sample *sample, mc_result *out);
/* Overwrite the reference position after the server rejects/corrects a move
   (rubber-banding). Does not change debt. Ignored if the state is not
   initialized or any coordinate is non-finite or above cfg->max_coord. */
void mc_move_set_position(mc_move_state *st, const mc_move_config *cfg, const double pos[3]);
double mc_move_score(const mc_move_state *st, const mc_move_config *cfg);

/* ------------------------------------------------------------------------ */
/* Action rate limiting                                                     */
/* ------------------------------------------------------------------------ */
/*
 * Generic Cell Rate Algorithm (virtual scheduling form). An action at time t
 * conforms if t >= tat - tolerance, after which tat = max(t, tat) + min_interval.
 * Nonconforming actions do not advance tat, add 1 to debt, and should be
 * rejected by the game. Use one state per (player, weapon/action).
 *
 * Actions are fed in arrival order. One older than an action already seen
 * is rejected as MC_REASON_STALE without debt, unless reorder_window > 0.
 * That is meant for client timestamps, which arrive out of order after
 * loss, retransmission, jitter or a lag spike (server receive times never
 * go backwards, so the window has no effect on them). With the window, a
 * reordered action is checked if it is at most reorder_window seconds older
 * than the newest action seen and, once more than MC_RATE_HISTORY actions
 * have been accepted, newer than the oldest of the last MC_RATE_HISTORY
 * (older ones are only summarized). It is accepted if the accepted actions,
 * sorted by time and including it, still conform to the rule above;
 * otherwise it is rejected with MC_REASON_RATE and charged like any other
 * nonconforming action. Older actions, and exact repeats of a remembered
 * time, are still STALE. Actions that arrive in time order get exactly the
 * same results with or without the window.
 *
 * In every case the accepted actions sorted by time conform to
 * GCRA(min_interval, tolerance), so no arrival order lets more actions
 * through than the rate allows. What the window adds is that a client can
 * fill gaps it left in the last reorder_window seconds, which it could also
 * do without the window by stamping its actions late. Either way, bound how
 * far an action time may lag (or lead) the client's validated clock
 * (mc_clock) before calling.
 */

/* Accepted actions an mc_rate_state remembers for the reorder window. */
#define MC_RATE_HISTORY 32

typedef struct mc_rate_config {
    double min_interval;    /* s between actions, e.g. 60.0 / rpm. Default 0.1 */
    double tolerance;       /* s an action may come early. Default 0.02 */
    double budget;          /* nonconforming actions before violation. Default 3 */
    double budget_recovery; /* debt forgiven per second. Default 0.2 */
    double suspect_score;   /* Default 0.5 */
    double max_time;        /* Default 1e9 */
    double reorder_window;  /* s an action may arrive after newer ones and still
                               be checked; 0 rejects it as stale. Default 0 */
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
    uint64_t reordered; /* accepted although older than an action already seen */
    /* Reorder window only: the latest accepted action times, ascending, and
       tat as it was before recent[0] (-DBL_MAX while none was forgotten). */
    double recent[MC_RATE_HISTORY];
    double recent_tat;
    uint32_t recent_count;
} mc_rate_state;

/* Reject the action if any of these bits is set in mc_result.reasons. */
#define MC_RATE_REJECT_MASK (MC_REASON_RATE | MC_REASON_STALE | MC_REASON_INVALID_INPUT)

void mc_rate_config_default(mc_rate_config *cfg);
int mc_rate_config_validate(const mc_rate_config *cfg);
void mc_rate_init(mc_rate_state *st, const mc_rate_config *cfg);
mc_verdict mc_rate_update(mc_rate_state *st, const mc_rate_config *cfg,
                          double time, mc_result *out);
double mc_rate_score(const mc_rate_state *st, const mc_rate_config *cfg);

/* ------------------------------------------------------------------------ */
/* Saving and loading state                                                 */
/* ------------------------------------------------------------------------ */
/*
 * Write a checker's state to a byte buffer and read it back, to hand a
 * player over to another server instance or to save a session. The state
 * structs can be copied within one build, but only this layout is stable.
 * A loaded state continues where the saved one stopped: the same input gives
 * bit-identical results.
 *
 * serialize writes mc_*_state_serialized_size(st) bytes to buf. It returns 0
 * on success, or -1 without writing anything if a pointer is NULL, size is
 * too small, cfg doesn't pass its *_config_validate(), or a checker running
 * cfg can't be in state st (st was never initialized, or its config was
 * changed on the way, for example).
 *
 * deserialize takes the exact size of the snapshot. It returns 0 on success,
 * or -1 without touching st if a pointer is NULL, cfg doesn't pass its
 * *_config_validate(), or the snapshot
 *   - has the wrong size, type tag or version;
 *   - contains NaN, an infinity or a value outside its range;
 *   - contradicts itself, e.g. a debt without the reason that raised it, more
 *     time credit than the client time claimed in the current rate window
 *     leaves, or remembered actions that don't conform or don't lead to tat;
 *   - doesn't fit cfg: the values have to be possible with its limits, and
 *     up_axis and whether the reorder window is on have to be the same as when
 *     the state was saved. The size of the window may differ. Other changes to
 *     the config are not noticed, so use the same one on both sides.
 *
 * What loading can't notice is a wrong value that is possible too. The state
 * is then as strict as cfg makes any other, but not the one that was saved:
 *   all    counters, reasons_seen and times can be others that fit together
 *   clock  credit can be higher, up to the limit above; rate can be another
 *   move   debts can be lower, down to 0: a clean record. Another last_pos is
 *          a free teleport. Another ground_height, rise_excess or air_time
 *          leaves the rest of one jump unchecked, and another movement state
 *          gives the player its limits for up to state_grace
 *   rate   debt can be lower, down to 0; tat and the remembered times can be
 *          earlier, as if the player had last fired a while ago
 * With budget_recovery 0, mc_move never lowers penalty_debt and mc_rate never
 * lowers debt. Loading doesn't notice a lower one in that case either.
 *
 * A snapshot is NOT authenticated. Anyone who can change one can clear a
 * player's record. If it passes through anything you don't trust (the client
 * above all), add a MAC that also covers the player, the checker and a
 * session or sequence number, and verify it before calling deserialize. A
 * client can still withhold its snapshot; don't reward that with a clean
 * record.
 *
 * Times are saved as you fed them in, and have to go on from there after
 * loading. If the new server's clock is behind, input is rejected until it
 * catches up, and if that takes longer than the player's time credit lasts,
 * mc_clock then flags an honest player. If it is ahead, the difference counts
 * as time that has passed. If the client's clock starts over, call
 * mc_clock_resync, and initialize mc_move and mc_rate instead of loading them.
 *
 * Layout, version 1. No padding; integers are little-endian, f64 is the
 * IEEE-754 bit pattern of a double as a little-endian u64.
 *
 *   all    u8 tag ('C' clock, 'M' move, 'R' rate), u8 version (1)
 *   clock  f64 last_server, last_client, credit, win_server, win_client, rate;
 *          u32 has_rate, initialized, reasons_seen;
 *          u64 packets, invalid, stale, resyncs
 *   move   u32 up_axis (from the config);
 *          f64 last_client, last_server, last_pos[3], last_vel[2], speed_debt,
 *              vertical_debt, penalty_debt, ground_height, air_time,
 *              rise_excess, state_change_time;
 *          u32 cur_state, prev_state, has_vel, initialized, reasons_seen;
 *          u64 samples, invalid, stale, teleports
 *   rate   u32 1 if the config's reorder_window is > 0, else 0;
 *          f64 tat, debt, last_time;
 *          u32 initialized, reasons_seen;
 *          u64 events, rejected, invalid, reordered;
 *          u32 recent_count;
 *          f64 recent_tat (0 if recent_count is 0), recent[recent_count]
 */

/* Sizes in bytes. An mc_rate snapshot has 8 per remembered action, so it is
   only 82 bytes long without the reorder window. */
#define MC_CLOCK_STATE_SERIALIZED_SIZE 94
#define MC_MOVE_STATE_SERIALIZED_SIZE 170
#define MC_RATE_STATE_SERIALIZED_MAX (82 + 8 * MC_RATE_HISTORY)

/* Bytes serialize needs for st; 0 if st is NULL or can't be serialized. */
size_t mc_clock_state_serialized_size(const mc_clock_state *st);
size_t mc_move_state_serialized_size(const mc_move_state *st);
size_t mc_rate_state_serialized_size(const mc_rate_state *st);

int mc_clock_state_serialize(const mc_clock_state *st, const mc_clock_config *cfg,
                             uint8_t *buf, size_t size);
int mc_move_state_serialize(const mc_move_state *st, const mc_move_config *cfg,
                            uint8_t *buf, size_t size);
int mc_rate_state_serialize(const mc_rate_state *st, const mc_rate_config *cfg,
                            uint8_t *buf, size_t size);

int mc_clock_state_deserialize(mc_clock_state *st, const mc_clock_config *cfg,
                               const uint8_t *buf, size_t size);
int mc_move_state_deserialize(mc_move_state *st, const mc_move_config *cfg,
                              const uint8_t *buf, size_t size);
int mc_rate_state_deserialize(mc_rate_state *st, const mc_rate_config *cfg,
                              const uint8_t *buf, size_t size);

#ifdef __cplusplus
}
#endif

#endif /* MOVECHECK_H */
