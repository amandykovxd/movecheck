/* SPDX-License-Identifier: MIT */
#include "mc_internal.h"

const char *mc_version(void) { return MOVECHECK_VERSION_STRING; }

const char *mc_reason_name(uint32_t reason_bit)
{
    switch (reason_bit) {
    case MC_REASON_INVALID_INPUT: return "invalid_input";
    case MC_REASON_STALE: return "stale";
    case MC_REASON_CLOCK_AHEAD: return "clock_ahead";
    case MC_REASON_SPEED: return "speed";
    case MC_REASON_ACCEL: return "accel";
    case MC_REASON_TELEPORT: return "teleport";
    case MC_REASON_VERTICAL: return "vertical";
    case MC_REASON_HOVER: return "hover";
    case MC_REASON_COLLISION: return "collision";
    case MC_REASON_RATE: return "rate";
    default: return "unknown";
    }
}

const char *mc_verdict_name(mc_verdict verdict)
{
    switch (verdict) {
    case MC_VERDICT_OK: return "ok";
    case MC_VERDICT_SUSPECT: return "suspect";
    case MC_VERDICT_VIOLATION: return "violation";
    default: return "unknown";
    }
}
