/*
 * movecheck - server-side movement and timing validation for multiplayer games.
 *
 * SPDX-License-Identifier: MIT
 *
 * Independent checkers, each with a caller-owned config and state struct:
 *
 *   mc_clock_*  speedhack / clock-drift detection (in progress)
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

#ifdef __cplusplus
}
#endif

#endif /* MOVECHECK_H */
