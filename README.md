# movecheck

[![CI](https://github.com/amandykovxd/movecheck/actions/workflows/ci.yml/badge.svg)](https://github.com/amandykovxd/movecheck/actions/workflows/ci.yml)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)

Server-side movement and timing validation for multiplayer games, in plain C99.

Client-side anticheat can be bypassed; an authoritative server should still
sanity-check what clients *claim*. movecheck is a small, engine-agnostic
library you call on the server once per received input.

> Status: **early development.** Clock/speedhack, movement and action-rate
> checkers are implemented and tested. The API will change before 1.0.

## Clock / speedhack checker (`mc_clock`)

A speedhack makes the client's simulation clock run faster than real time,
so the client claims more simulated time than the server saw pass. For every
packet carrying the client's simulation time, the checker updates a bounded
"time credit" bucket:

```
credit = clamp(credit + server_elapsed * (1 + drift_tolerance) - client_elapsed,
               -credit_cap, credit_cap)
```

and reports a VIOLATION when `credit <= 0`.

- **No false positives** while the spread of one-way delay the player sees
  (jitter plus lag spikes) stays below `credit_cap`: the sum telescopes, so
  an honest client's credit never drops below `credit_cap - spread`.
- **Detection time** for a clock at rate `r` is at most
  `credit_cap / (r - 1 - drift_tolerance)`: with the defaults (0.5 s, 1%)
  that is 5.6 s for 1.1x and 0.51 s for 2x.
- Reordered and duplicated packets add no client time, so they can neither
  cause false positives nor be used to bank credit.
- NaN, infinities, out-of-range values and a server clock going backwards
  are reported as `MC_REASON_INVALID_INPUT` without touching the state.

Each update returns a score in [0, 1], a verdict (`ok` / `suspect` /
`violation`) and reason codes. A smoothed clock-rate estimate (e.g. 1.30)
is kept in the state for logging.

```c
#include <movecheck/movecheck.h>

mc_clock_config cfg;
mc_clock_config_default(&cfg);             /* credit_cap 0.5 s, drift 1% */
if (mc_clock_config_validate(&cfg) != 0) abort();

mc_clock_state player;                     /* one per player, caller-owned */
mc_clock_init(&player, &cfg);

/* for every input packet, in arrival order */
mc_result r;
mc_clock_update(&player, &cfg, client_tick * tick_interval, server_monotonic_now, &r);
if (r.verdict == MC_VERDICT_VIOLATION) { /* resync / flag / kick per your policy */ }
```

No heap allocation, no global state, no I/O; thread-compatible (one state
per player).

## Movement checker (`mc_move`)

Validates the positions a client reports against per-state limits
(walk/sprint/vehicle/..., up to 8 states) for horizontal speed, rise and
fall speed, and optionally acceleration.

- Speed overshoot goes into signed buckets,
  `debt = max(0, debt + distance - max_speed * (1 + tol) * dt)`, so moving
  below the limit pays back earlier overshoot and position noise cancels.
  At 1.3x walking speed (6 u/s) the default budget of 2 units is exhausted
  in 1.33 s.
- A single step overshooting by more than `teleport_distance` is an
  immediate VIOLATION (`MC_REASON_TELEPORT`). Mark server-initiated
  relocations with `MC_SAMPLE_TELEPORT_OK`; after rejecting a move, call
  `mc_move_set_position` with the authoritative position.
- `dt` is the client's time step, capped at the server-observed interval
  plus `max_time_skew`, so a forged timestamp can't buy distance. Sustained
  clock speedhacks are `mc_clock`'s job — run both.
- Optional engine hooks: `ground_distance` enables jump-height and hover
  checks, `segment_blocked` enables a noclip check. Both are plain C function
  pointers with a `void *user`.
- `state_grace` applies the more permissive of the old and new state for a
  short window after a state change; `extra_allowance` covers knockback and
  moving platforms the server applied itself.

```c
mc_move_config mv;
mc_move_config_default(&mv);              /* state 0: 6 u/s, Z-up */
mv.state_count = 2;
mv.states[1] = mv.states[0];
mv.states[1].max_speed = 9.0;             /* sprint */
mc_move_state st;
mc_move_init(&st, &mv);

mc_move_sample s = {0};
s.client_time = client_time;  s.server_time = server_now;
s.pos[0] = x;  s.pos[1] = y;  s.pos[2] = z;
s.state = sprinting ? 1 : 0;              /* as the SERVER sees it */
mc_move_update(&st, &mv, &s, &r);
```

## Action rate checker (`mc_rate`)

Validates action cadence such as weapon fire rate with the Generic Cell Rate
Algorithm: an action at `t` conforms if `t >= TAT - tolerance`, then
`TAT = max(t, TAT) + min_interval`. Nonconforming actions should be dropped
by the game (`r.reasons & MC_RATE_REJECT_MASK`); they don't advance the
schedule, so a client firing 1.5x too fast gets every other shot rejected.
Each one adds 1 to a leaky debt; VIOLATION when it reaches `budget`.

Actions sent no faster than `min_interval` and observed through a delay
spread of at most `tolerance` always conform. Prefer timing actions by the
client's (clock-validated) timestamp: then `tolerance` only has to cover
frame quantization.

```c
mc_rate_config rifle;
mc_rate_config_default(&rifle);
rifle.min_interval = 60.0 / 600.0;   /* 600 RPM */
rifle.tolerance = 0.02;
mc_rate_state st;                    /* one per player per weapon */
mc_rate_init(&st, &rifle);

mc_rate_update(&st, &rifle, shot_client_time, &r);
if (r.reasons & MC_RATE_REJECT_MASK) { /* don't apply this shot */ }
```

## Building

```sh
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

## License

MIT, see [LICENSE](LICENSE). Contributions welcome, see
[CONTRIBUTING.md](CONTRIBUTING.md); security reports, see [SECURITY.md](SECURITY.md).
