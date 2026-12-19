# movecheck

[![CI](https://github.com/amandykovxd/movecheck/actions/workflows/ci.yml/badge.svg)](https://github.com/amandykovxd/movecheck/actions/workflows/ci.yml)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)

Server-side movement and timing validation for multiplayer games, in plain C99.

Client-side anticheat can be bypassed; an authoritative server should still
sanity-check what clients *claim*. movecheck is a small, engine-agnostic
library you call on the server once per received input.

> Status: **early development, not released yet.** The three checkers below
> are implemented, unit/property tested, fuzzed and green in CI. Packaging
> (install/find_package/pkg-config), a C++ wrapper, examples, an evaluation
> simulator and longer design docs are **not done yet** — see
> [Status and roadmap](#status-and-roadmap). The API will change before 1.0.

## Threat model

What server-side checks like these **can** catch, given the server receives
the client's claimed time, position and actions:

- **Clock speedhacks** (client simulation runs faster than real time): the
  client claims more simulated time than the server saw pass.
- **Movement beyond what the game allows**: too fast for the current
  movement state, teleports, rising/hovering without support, moving through
  geometry (the last two need your engine's collision queries via callbacks).
- **Action cadence violations**: firing faster than the weapon's RPM, ability
  spam, forged action timestamps.

What they **cannot** catch:

- Aimbots, triggerbots, wallhacks/ESP, radar, information leaks. Those need
  server-side visibility culling, statistical aim analysis or client-side
  protection.
- Cheats that stay inside the configured limits: a 1.04x speed cheat with a
  5% tolerance, a lag switch that stays within the delay spread you tolerate,
  macros that fire exactly at the legal rate.
- Anything when the server trusts the client for the state that defines the
  limits (e.g. the client says "I'm in a vehicle"). Limits must come from
  server-side state.

Bounded gains you are explicitly allowing (see the checker sections below):

- `mc_clock`: an attacker can bank at most `credit_cap` seconds of extra time
  plus `drift_tolerance` seconds per second.
- `mc_move`: `speed_tolerance` (default 5%) above each limit, plus `budget`
  units of accumulated overshoot before a violation; at most
  `teleport_distance` in one step without an immediate verdict.
- `mc_rate`: actions may come `tolerance` seconds early, and the debt leaks
  at `budget_recovery` per second.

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
if (r.verdict == MC_VERDICT_VIOLATION) { /* correct / flag / kick per your policy */ }
```

**Recovering after a violation.** Left alone, the bucket sits at
`-credit_cap` after a sustained speedhack and an honest clock only earns
back `drift_tolerance` seconds per second, so the player stays in VIOLATION
for up to `credit_cap / drift_tolerance` seconds (50 s with the defaults).
If your server corrects the client's clock (rewinds it to the server tick),
call `mc_clock_resync` with the times of the first packet the client sent
after applying the correction:

```c
/* client acknowledged the correction in this packet */
mc_clock_resync(&player, &cfg, client_tick * tick_interval, server_monotonic_now);
```

This refills the bucket and re-anchors the checker; counters, `reasons_seen`
and the new `resyncs` counter are kept. Drop packets the client sent before
the correction, and only resync when you really corrected the client: each
resync gives the client a fresh `credit_cap` of lead, so resyncing on every
violation without correcting anything lets a speedhack run unchecked.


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

## Guarantees

- No heap allocation, no global mutable state, no I/O; you own the config
  and state structs. Thread-compatible: one state per player, different
  players may be updated on different threads.
- Total: every update function accepts any input (NaN, infinities, huge
  values, reordered or duplicated packets) without crashing or producing a
  non-finite score; invalid input is reported as `MC_REASON_INVALID_INPUT`
  and leaves the state untouched. Checked by a libFuzzer target (120 s per CI
  run), a seeded `fuzz_smoke` CTest on every compiler, and an ASan/UBSan
  build of the whole test suite.
- Deterministic: IEEE-754 doubles using only `+ - * /`, comparisons and
  `sqrt`; built with `-ffp-contract=off` on GCC/Clang. A golden-hash test
  (`tests/test_determinism.c`) checks bit-identical results on Linux
  x86-64 (gcc, clang), macOS arm64 and Windows x64 (MSVC) in CI. Don't build
  with `-ffast-math` or `/fp:fast`.

## Building

Plain C99, no dependencies beyond libm. Either compile the four files in
`src/` into your project with `include/` on the include path, or:

```sh
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

Options: `MOVECHECK_BUILD_TESTS`, `MOVECHECK_WERROR`,
`MOVECHECK_SANITIZE` (ASan+UBSan), `MOVECHECK_BUILD_FUZZ` (clang/libFuzzer).
`add_subdirectory(movecheck)` works and builds tests only when top-level.
There are no install rules yet ([#5](https://github.com/amandykovxd/movecheck/issues/5)).

## Limitations

- Needs a client timestamp or tick number in your protocol; without it
  `mc_clock` can't work. Limits must come from server-side state.
- `mc_clock` tolerates lag spikes only up to `credit_cap`; a longer spike is
  indistinguishable from a burst of forged time and is flagged (there is a
  test that pins this down). After a violation, recovery takes up to
  `credit_cap / drift_tolerance` seconds unless the server corrects the
  client and calls `mc_clock_resync`.
- `mc_move` knows nothing about slopes, ladders, water or scripted motion
  unless you model them as states, `extra_allowance` or hooks. Sustained
  clock speedhacks with legal per-tick movement are not caught by `mc_move`;
  run `mc_clock` too.
- `mc_rate` in client-timestamp mode rejects honest actions that arrive
  reordered ([#10](https://github.com/amandykovxd/movecheck/issues/10)).
- No real-traffic evaluation yet. Detection times quoted above are the
  closed-form bounds, asserted by unit tests on synthetic traces.

## Status and roadmap

Done: `mc_clock` (with `mc_clock_resync`), `mc_move`, `mc_rate`; unit and property tests; fuzzing;
sanitizers; determinism test; CI on Linux/macOS/Windows.

Not done yet (contributions welcome; *good first issue* ones are small):

- [#4](https://github.com/amandykovxd/movecheck/issues/4) C++11 wrapper header
- [#5](https://github.com/amandykovxd/movecheck/issues/5) CMake install, `find_package`, pkg-config
- [#6](https://github.com/amandykovxd/movecheck/issues/6) examples (quickstart, minimal UDP server)
- [#7](https://github.com/amandykovxd/movecheck/issues/7) evaluation simulator and a measured detection / false-positive table
- [#8](https://github.com/amandykovxd/movecheck/issues/8) design document with full derivations
- [#9](https://github.com/amandykovxd/movecheck/issues/9) Godot / Unreal integration snippets
- [#10](https://github.com/amandykovxd/movecheck/issues/10), [#12](https://github.com/amandykovxd/movecheck/issues/12), [#13](https://github.com/amandykovxd/movecheck/issues/13), [#14](https://github.com/amandykovxd/movecheck/issues/14): reorder window for `mc_rate`, fuzz corpus, single-header build, state serialization

## License

MIT, see [LICENSE](LICENSE). Contributions welcome, see
[CONTRIBUTING.md](CONTRIBUTING.md); security reports, see [SECURITY.md](SECURITY.md).
