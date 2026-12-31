# movecheck

[![CI](https://github.com/amandykovxd/movecheck/actions/workflows/ci.yml/badge.svg)](https://github.com/amandykovxd/movecheck/actions/workflows/ci.yml)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)

Server-side movement and timing validation for multiplayer games, in plain C99.

Client-side anticheat can be bypassed; an authoritative server should still
sanity-check what clients *claim*. movecheck is a small, engine-agnostic
library you call on the server once per received input.

> Status: **early development, not released yet.** The three checkers below
> are implemented, unit/property tested, fuzzed and green in CI. Packaging
> (install/find_package/pkg-config), a C++ wrapper, examples and longer
> design docs are **not done yet** — see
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
  at `budget_recovery` per second. With `reorder_window`, a client can also
  fill gaps it left in the last `reorder_window` seconds, but never get
  above the rate.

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

**Actions that arrive out of order.** Actions are fed in arrival order, and
with client timestamps some arrive after newer ones (loss and
retransmission, jitter, lag spikes). By default such an action is rejected
as `MC_REASON_STALE` without debt, which drops honest shots on bad
connections. Set `reorder_window` to check them instead:

```c
rifle.reorder_window = 1.0;          /* seconds; default 0 = off */
```

A late action is then accepted if it is at most `reorder_window` seconds
older than the newest action seen and keeps its distance from the accepted
actions on both sides: the state remembers the `MC_RATE_HISTORY` (32)
newest accepted times and replays the algorithm with the late action
inserted. If it doesn't fit, it is rejected with `MC_REASON_RATE` and
charged like an early action, so shuffling rapid fire on purpose doesn't
hide it. It stays stale if it is later than the window, repeats a
remembered time, or is older than all remembered times after some were
forgotten. Actions that arrive in order get exactly the same results as
without the window.

- Whatever the arrival order, the accepted actions sorted by time conform
  to GCRA(`min_interval`, `tolerance`): no order lets more actions through
  than the rate allows. This is property-tested and checked by the fuzzer.
- What a client can do with the window is fill gaps it left in the last
  `reorder_window` seconds and send those actions late, all at once. It can
  do the same without the window by stamping its actions late, so in
  either mode reject action times that lag (or lead) the client's validated
  clock by more than you allow.
- Choose `reorder_window` to cover how late actions arrive on the
  connections you support. In the simulator, 1 s cuts the honest shots
  rejected on the poor profile from 10.8% to 1.0%, and rapid fire is
  detected as fast or faster (see [Evaluation](#evaluation-synthetic-traces)).
- The history makes `mc_rate_state` larger whether or not the window is
  on: 336 bytes instead of 56 on 64-bit platforms. Server receive times
  never go backwards, so the window has no effect when you time actions by
  those.

## Saving and loading state

A checker's state can be written to a byte buffer and read back, to hand a
player over to another server instance or to keep a session across a restart.
The loaded state continues where the saved one stopped, with bit-identical
results.

```c
/* old instance */
uint8_t buf[MC_CLOCK_STATE_SERIALIZED_SIZE];
if (mc_clock_state_serialize(&player, &cfg, buf, sizeof buf) != 0) { /* player never ran with cfg */ }

/* new instance, same config */
if (mc_clock_state_deserialize(&player, &cfg, buf, sizeof buf) != 0)
    mc_clock_init(&player, &cfg);          /* rejected: start afresh */
```

`mc_move` and `mc_rate` have the same functions.
`mc_*_state_serialized_size(&st)` returns the number of bytes a state needs.

| Checker | Snapshot size | Single-bit flips rejected |
|---|---|---|
| `mc_clock` | 94 bytes | 336 of 752 |
| `mc_move` | 170 bytes | 430 of 1360 |
| `mc_rate` | 82 bytes | 447 of 656 |
| `mc_rate` with `reorder_window` | 82 bytes + 8 per remembered action, at most 338 | 1288 of 2704 |

The last column was measured on one snapshot each from the middle of an honest
session. To reproduce the table: `ctest --test-dir build -R test_snapshot -V`.
The layout is little-endian on every platform, starts with a type tag and a
version byte, and is written down in `movecheck.h`.

**What loading checks.** Size, tag and version; NaN, infinities and ranges;
whether the fields agree with each other (debt needs a reason that raised it,
time credit has to fit the client time claimed in the current rate window,
remembered actions have to conform and lead to the saved `TAT`); and whether
all of it is possible with the config you pass. If not, the function returns -1
and doesn't touch the state.

**What it can't notice.** A wrong value that is possible too, like the flips in
the table that weren't rejected: less debt (down to none), more time credit (up
to what the rate window allows), another position, other times, movement states
or counters. `movecheck.h` lists what that means for each checker. Nor does it
notice a different config, as long as the values are possible with it: only
`up_axis` and whether `reorder_window` is on are saved.

**A snapshot is not authenticated.** Whoever can change one can clear a
player's record. If it passes through anything you don't trust, the game client
above all, add a MAC (HMAC-SHA-256, for example) that also covers the player,
the checker and a session or sequence number, so that an old snapshot can't be
used again, and verify it before loading. A client can still withhold or break
its snapshot, so don't reward that with a clean record.

**Times have to go on.** Server times on the new instance have to continue
those of the old one. If the clocks differ, shift the new one's times, and count
the time the transfer took. If the new clock is behind, input is rejected until
it catches up, and if that takes longer than the time credit the player has left
(at most `credit_cap`), `mc_clock` then flags an honest player. If it is ahead,
the difference counts as time that has passed.
If the client's clock starts over, call `mc_clock_resync`, and
`mc_move_init` and `mc_rate_init` instead of loading those two.

## Evaluation (synthetic traces)

`tools/mcsim` generates seeded player sessions, delivers their packets to the
checkers **in server arrival order**, and reports per configuration:

- **honest FPR**: share of honest sessions with at least one VIOLATION (when
  none are flagged, the 95% upper bound is given in parentheses);
- **detection**: share of cheating sessions flagged by a packet sent at or
  after the cheat started, so earlier false alarms don't count;
- **time to detect**: median / p95 seconds from cheat onset to the arrival of
  the first flagged packet.

**These traces are synthetic.** The network profiles below are plausible
parameter choices, not fitted to real traffic, so read the numbers as how
the checkers behave under the stated model, not as a prediction for your
game. Measured with:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build
./build/tools/mcsim --seed 1    # 2000 honest + 500 cheating sessions per cell, 120 s each
```

on macOS arm64 (Apple clang 21); results may differ in the last digit on
other platforms because the simulator uses libm's `log`/`pow`/`sin`/`cos`.

Model: the client runs a 60 Hz simulation on its own clock (honest drift
within ±0.2%) and sends one packet per tick with its time and position.
Each player gets a base one-way delay from the profile's range plus
exponential jitter, an occasional Pareto-tailed extra delay (capped at 1 s),
Gilbert-Elliott burst loss, duplicates, and lag spikes that hold packets and
release them together. Honest players run (mostly at the 6 u/s limit), stop,
jump (0.9 u high) and fire 600 RPM bursts; shots are reliable messages, a lost
one is resent one RTT later. Cheats start 20-60 s into the session:

- clock speedhack 1.1x / 1.3x / 2x: the client clock and its packet rate both
  run faster, movement per tick stays legal;
- movement speed 1.1x / 1.3x; one teleport of 3-30 units; fly up to 3-6 units
  and hover;
- rapid fire 1.1x-2x, with shots timed between frames (at most one 144 Hz
  frame of delay).

Network profiles:

| profile | base delay | jitter mean | tail p / xm | avg loss | dup | spikes/min, length |
|---|---|---|---|---|---|---|
| LAN | 1-5 ms | 0.5 ms | 0.001 / 5 ms | 0.02% | 0.05% | 0.0, 0-0 ms |
| good | 15-50 ms | 3.0 ms | 0.005 / 20 ms | 0.33% | 0.10% | 0.2, 50-200 ms |
| typical | 30-100 ms | 8.0 ms | 0.01 / 40 ms | 2.31% | 0.20% | 1.0, 100-400 ms |
| poor | 80-250 ms | 20.0 ms | 0.03 / 80 ms | 9.13% | 0.50% | 3.0, 200-800 ms |

### `mc_clock` (drift_tolerance 0.01)

Cells: detection rate, median / p95 time to detect.

| profile | credit_cap | honest FPR | clock 1.1x | clock 1.3x | clock 2x |
|---|---|---|---|---|---|
| LAN | 0.25 s | 0 (<0.15%) | 100.0%, 2.79 / 2.86 s | 100.0%, 0.88 / 0.89 s | 100.0%, 0.27 / 0.28 s |
| LAN | 0.50 s | 0 (<0.15%) | 100.0%, 5.57 / 5.70 s | 100.0%, 1.74 / 1.76 s | 100.0%, 0.52 / 0.53 s |
| LAN | 1.00 s | 0 (<0.15%) | 100.0%, 11.12 / 11.37 s | 100.0%, 3.46 / 3.50 s | 100.0%, 1.03 / 1.04 s |
| good | 0.25 s | 0 (<0.15%) | 100.0%, 2.73 / 2.82 s | 100.0%, 0.88 / 0.91 s | 100.0%, 0.29 / 0.31 s |
| good | 0.50 s | 0 (<0.15%) | 100.0%, 5.52 / 5.66 s | 100.0%, 1.74 / 1.78 s | 100.0%, 0.54 / 0.56 s |
| good | 1.00 s | 0 (<0.15%) | 100.0%, 11.08 / 11.32 s | 100.0%, 3.47 / 3.51 s | 100.0%, 1.05 / 1.07 s |
| typical | 0.25 s | 19.60% | 100.0%, 2.64 / 2.79 s | 100.0%, 0.88 / 0.93 s | 100.0%, 0.31 / 0.35 s |
| typical | 0.50 s | 0 (<0.15%) | 100.0%, 5.40 / 5.60 s | 100.0%, 1.74 / 1.80 s | 100.0%, 0.56 / 0.61 s |
| typical | 1.00 s | 0 (<0.15%) | 100.0%, 10.94 / 11.26 s | 100.0%, 3.46 / 3.53 s | 100.0%, 1.07 / 1.11 s |
| poor | 0.25 s | 94.20% | 100.0%, 1.33 / 2.66 s | 100.0%, 0.64 / 1.00 s | 100.0%, 0.32 / 0.47 s |
| poor | 0.50 s | 49.45% | 100.0%, 3.79 / 5.41 s | 100.0%, 1.48 / 1.86 s | 100.0%, 0.57 / 0.73 s |
| poor | 1.00 s | 0 (<0.15%) | 100.0%, 9.35 / 11.06 s | 100.0%, 3.20 / 3.59 s | 100.0%, 1.07 / 1.23 s |

`credit_cap` has to exceed the longest lag spike: the poor profile has spikes
up to 0.8 s, so caps of 0.25 and 0.5 s give false positives there, and 1 s
doesn't. On LAN, detection times match the bound
`credit_cap / (r - 1 - drift_tolerance)`; on worse connections they are
shorter because jitter has already used up part of the credit.

### `mc_move` (defaults: 6 u/s, 5% tolerance, budget 2, flat-ground hook)

| profile | honest FPR | speed 1.1x | speed 1.3x | teleport | fly/hover |
|---|---|---|---|---|---|
| LAN | 0 (<0.15%) | 100.0%, 11.56 / 40.16 s | 100.0%, 1.34 / 6.38 s | 100.0%, 0.01 / 0.02 s | 100.0%, 0.87 / 1.81 s |
| good | 0 (<0.15%) | 100.0%, 11.50 / 33.59 s | 100.0%, 1.38 / 6.76 s | 100.0%, 0.04 / 0.06 s | 100.0%, 0.91 / 1.83 s |
| typical | 0 (<0.15%) | 100.0%, 11.98 / 36.31 s | 100.0%, 1.42 / 6.60 s | 100.0%, 0.08 / 0.12 s | 100.0%, 0.96 / 1.88 s |
| poor | 0 (<0.15%) | 99.8%, 11.57 / 35.42 s | 100.0%, 1.59 / 6.37 s | 99.8%, 0.20 / 0.28 s | 100.0%, 1.13 / 2.02 s |

A 1.1x speed cheat is only 5% above the tolerated speed, so it takes a while
to use up the budget, and longer when the player isn't running flat out.
A step shorter than `teleport_distance` is only flagged once its excess
exceeds `budget`, so short teleports are not guaranteed to be caught; 1 of
500 went unflagged on the poor profile.

### `mc_rate` (600 RPM, budget 3, recovery 0.2/s)

"client" times actions by the client's timestamp, "server" by the server
receive time, and "client + 1 s window" is client timing with
`reorder_window = 1.0`. Without the window, every honest shot that arrives
after a newer one is rejected as stale (not charged); in client mode those
are all of the honest rejections. With a 1 s window the only ones left are
shots that arrive more than 1 s behind a newer shot. Client timing, 20 ms
tolerance:

| profile | reorder window | honest FPR | honest shots rejected | fire 1.1x | fire 1.3x | fire 1.5x | fire 2x |
|---|---|---|---|---|---|---|---|
| LAN | off | 0 (<0.15%) | 0.001% | 100.0%, 5.74 / 13.52 s | 100.0%, 2.39 / 5.98 s | 100.0%, 1.69 / 4.82 s | 100.0%, 1.44 / 4.51 s |
| LAN | 1 s | 0 (<0.15%) | 0.000% | 100.0%, 5.74 / 13.52 s | 100.0%, 2.39 / 5.98 s | 100.0%, 1.69 / 4.82 s | 100.0%, 1.44 / 4.51 s |
| good | off | 0 (<0.15%) | 0.203% | 100.0%, 5.72 / 13.98 s | 100.0%, 2.46 / 6.31 s | 100.0%, 1.87 / 5.18 s | 100.0%, 1.58 / 4.53 s |
| good | 1 s | 0 (<0.15%) | 0.000% | 100.0%, 5.67 / 13.75 s | 100.0%, 2.46 / 6.09 s | 100.0%, 1.87 / 5.16 s | 100.0%, 1.58 / 4.50 s |
| typical | off | 0 (<0.15%) | 2.169% | 100.0%, 5.92 / 14.64 s | 100.0%, 2.55 / 6.23 s | 100.0%, 1.93 / 5.39 s | 100.0%, 1.84 / 4.55 s |
| typical | 1 s | 0 (<0.15%) | 0.011% | 100.0%, 5.32 / 13.66 s | 100.0%, 2.49 / 5.95 s | 100.0%, 1.88 / 5.25 s | 100.0%, 1.82 / 4.44 s |
| poor | off | 0 (<0.15%) | 10.811% | 100.0%, 9.26 / 22.42 s | 100.0%, 2.97 / 7.27 s | 100.0%, 2.41 / 6.05 s | 100.0%, 1.91 / 5.16 s |
| poor | 1 s | 0 (<0.15%) | 1.028% | 100.0%, 5.45 / 12.95 s | 100.0%, 2.65 / 5.97 s | 100.0%, 2.18 / 5.54 s | 100.0%, 1.70 / 4.81 s |

The window doesn't cost detection. Without it, rapid-fire shots that
arrived late were rejected as stale for free; with it, the ones that don't
fit are charged, so rapid fire is caught as fast or faster in every row of
the full table. With a 50 ms tolerance on the poor profile, 1.1x rapid
fire goes from 9.8% to 98.6% detected. Smaller windows leave more honest
shots rejected: on the poor profile 0.25 s, 0.5 s and 2 s leave 6.5%, 3.5%
and 0.15%.

<details>
<summary>Full table</summary>

| profile | timing | tolerance | honest FPR | honest shots rejected | of which stale | fire 1.1x | fire 1.3x | fire 1.5x | fire 2x |
|---|---|---|---|---|---|---|---|---|---|
| LAN | client | 20 ms | 0 (<0.15%) | 0.001% | 0.001% | 100.0%, 5.74 / 13.52 s | 100.0%, 2.39 / 5.98 s | 100.0%, 1.69 / 4.82 s | 100.0%, 1.44 / 4.51 s |
| LAN | client | 50 ms | 0 (<0.15%) | 0.001% | 0.001% | 96.8%, 22.28 / 56.44 s | 100.0%, 3.62 / 9.00 s | 100.0%, 2.34 / 6.11 s | 100.0%, 1.51 / 4.78 s |
| LAN | client | 100 ms | 0 (<0.15%) | 0.001% | 0.001% | 0% | 100.0%, 5.05 / 13.82 s | 100.0%, 3.03 / 7.47 s | 100.0%, 1.60 / 5.11 s |
| LAN | client + 1 s window | 20 ms | 0 (<0.15%) | 0.000% | 0.000% | 100.0%, 5.74 / 13.52 s | 100.0%, 2.39 / 5.98 s | 100.0%, 1.69 / 4.82 s | 100.0%, 1.44 / 4.51 s |
| LAN | client + 1 s window | 50 ms | 0 (<0.15%) | 0.000% | 0.000% | 96.8%, 22.28 / 56.44 s | 100.0%, 3.62 / 9.00 s | 100.0%, 2.34 / 6.11 s | 100.0%, 1.51 / 4.78 s |
| LAN | client + 1 s window | 100 ms | 0 (<0.15%) | 0.000% | 0.000% | 0% | 100.0%, 5.05 / 13.82 s | 100.0%, 3.03 / 7.47 s | 100.0%, 1.60 / 5.11 s |
| LAN | server | 20 ms | 0 (<0.15%) | 0.021% | 0.000% | 100.0%, 5.71 / 13.41 s | 100.0%, 2.39 / 5.94 s | 100.0%, 1.69 / 4.82 s | 100.0%, 1.44 / 4.51 s |
| LAN | server | 50 ms | 0 (<0.15%) | 0.005% | 0.000% | 96.8%, 23.25 / 58.41 s | 100.0%, 3.62 / 9.00 s | 100.0%, 2.34 / 6.11 s | 100.0%, 1.51 / 4.78 s |
| LAN | server | 100 ms | 0 (<0.15%) | 0.000% | 0.000% | 0% | 100.0%, 5.02 / 13.82 s | 100.0%, 3.00 / 7.47 s | 100.0%, 1.60 / 5.11 s |
| good | client | 20 ms | 0 (<0.15%) | 0.203% | 0.203% | 100.0%, 5.72 / 13.98 s | 100.0%, 2.46 / 6.31 s | 100.0%, 1.87 / 5.18 s | 100.0%, 1.58 / 4.53 s |
| good | client | 50 ms | 0 (<0.15%) | 0.203% | 0.203% | 96.4%, 24.75 / 58.47 s | 100.0%, 3.82 / 8.72 s | 100.0%, 2.62 / 6.89 s | 100.0%, 1.64 / 4.78 s |
| good | client | 100 ms | 0 (<0.15%) | 0.203% | 0.203% | 0% | 100.0%, 5.41 / 13.08 s | 100.0%, 3.27 / 8.05 s | 100.0%, 1.76 / 4.99 s |
| good | client + 1 s window | 20 ms | 0 (<0.15%) | 0.000% | 0.000% | 100.0%, 5.67 / 13.75 s | 100.0%, 2.46 / 6.09 s | 100.0%, 1.87 / 5.16 s | 100.0%, 1.58 / 4.50 s |
| good | client + 1 s window | 50 ms | 0 (<0.15%) | 0.000% | 0.000% | 96.6%, 24.18 / 57.56 s | 100.0%, 3.79 / 8.72 s | 100.0%, 2.62 / 6.89 s | 100.0%, 1.64 / 4.77 s |
| good | client + 1 s window | 100 ms | 0 (<0.15%) | 0.000% | 0.000% | 0% | 100.0%, 5.39 / 13.08 s | 100.0%, 3.26 / 8.01 s | 100.0%, 1.76 / 4.93 s |
| good | server | 20 ms | 0.30% | 0.713% | 0.000% | 100.0%, 5.28 / 11.97 s | 100.0%, 2.40 / 6.31 s | 100.0%, 1.85 / 5.18 s | 100.0%, 1.53 / 4.50 s |
| good | server | 50 ms | 0.05% | 0.385% | 0.000% | 97.8%, 22.73 / 51.79 s | 100.0%, 3.75 / 8.80 s | 100.0%, 2.61 / 6.85 s | 100.0%, 1.64 / 4.77 s |
| good | server | 100 ms | 0 (<0.15%) | 0.050% | 0.000% | 0% | 100.0%, 5.37 / 13.05 s | 100.0%, 3.26 / 8.01 s | 100.0%, 1.76 / 4.96 s |
| typical | client | 20 ms | 0 (<0.15%) | 2.169% | 2.169% | 100.0%, 5.92 / 14.64 s | 100.0%, 2.55 / 6.23 s | 100.0%, 1.93 / 5.39 s | 100.0%, 1.84 / 4.55 s |
| typical | client | 50 ms | 0 (<0.15%) | 2.169% | 2.169% | 85.4%, 31.30 / 66.99 s | 100.0%, 3.78 / 9.10 s | 100.0%, 2.67 / 6.32 s | 100.0%, 1.96 / 4.87 s |
| typical | client | 100 ms | 0 (<0.15%) | 2.169% | 2.169% | 0% | 100.0%, 5.86 / 14.10 s | 100.0%, 3.37 / 7.93 s | 100.0%, 2.10 / 4.95 s |
| typical | client + 1 s window | 20 ms | 0 (<0.15%) | 0.011% | 0.011% | 100.0%, 5.32 / 13.66 s | 100.0%, 2.49 / 5.95 s | 100.0%, 1.88 / 5.25 s | 100.0%, 1.82 / 4.44 s |
| typical | client + 1 s window | 50 ms | 0 (<0.15%) | 0.011% | 0.011% | 97.8%, 23.59 / 56.41 s | 100.0%, 3.55 / 8.47 s | 100.0%, 2.54 / 6.27 s | 100.0%, 1.92 / 4.76 s |
| typical | client + 1 s window | 100 ms | 0 (<0.15%) | 0.011% | 0.011% | 0% | 100.0%, 5.01 / 12.29 s | 100.0%, 3.08 / 7.31 s | 100.0%, 2.04 / 4.92 s |
| typical | server | 20 ms | 91.95% | 5.753% | 0.000% | 100.0%, 2.35 / 8.56 s | 100.0%, 1.48 / 4.89 s | 100.0%, 1.36 / 4.60 s | 100.0%, 1.26 / 4.12 s |
| typical | server | 50 ms | 28.05% | 2.693% | 0.000% | 100.0%, 11.21 / 32.53 s | 100.0%, 3.00 / 7.88 s | 100.0%, 2.14 / 6.01 s | 100.0%, 1.80 / 4.67 s |
| typical | server | 100 ms | 3.00% | 1.072% | 0.000% | 44.6%, 36.79 / 78.53 s | 100.0%, 4.58 / 12.29 s | 100.0%, 2.91 / 7.28 s | 100.0%, 2.00 / 4.88 s |
| poor | client | 20 ms | 0 (<0.15%) | 10.811% | 10.811% | 100.0%, 9.26 / 22.42 s | 100.0%, 2.97 / 7.27 s | 100.0%, 2.41 / 6.05 s | 100.0%, 1.91 / 5.16 s |
| poor | client | 50 ms | 0 (<0.15%) | 10.811% | 10.811% | 9.8%, 43.20 / 89.56 s | 100.0%, 5.12 / 12.98 s | 100.0%, 3.48 / 8.08 s | 100.0%, 2.11 / 5.52 s |
| poor | client | 100 ms | 0 (<0.15%) | 10.811% | 10.811% | 0% | 100.0%, 11.08 / 30.52 s | 100.0%, 4.79 / 11.64 s | 100.0%, 2.34 / 6.07 s |
| poor | client + 1 s window | 20 ms | 0 (<0.15%) | 1.028% | 1.028% | 100.0%, 5.45 / 12.95 s | 100.0%, 2.65 / 5.97 s | 100.0%, 2.18 / 5.54 s | 100.0%, 1.70 / 4.81 s |
| poor | client + 1 s window | 50 ms | 0 (<0.15%) | 1.028% | 1.028% | 98.6%, 22.25 / 60.25 s | 100.0%, 3.69 / 8.75 s | 100.0%, 2.84 / 6.32 s | 100.0%, 1.86 / 4.96 s |
| poor | client + 1 s window | 100 ms | 0 (<0.15%) | 1.028% | 1.028% | 0% | 100.0%, 5.34 / 13.16 s | 100.0%, 3.49 / 8.07 s | 100.0%, 2.01 / 5.16 s |
| poor | server | 20 ms | 100.00% | 20.484% | 0.000% | 100.0%, 0.76 / 3.70 s | 100.0%, 0.91 / 3.92 s | 100.0%, 0.96 / 4.06 s | 100.0%, 0.88 / 3.79 s |
| poor | server | 50 ms | 100.00% | 11.399% | 0.000% | 100.0%, 0.99 / 4.86 s | 100.0%, 1.07 / 4.27 s | 100.0%, 1.09 / 4.17 s | 100.0%, 0.93 / 3.82 s |
| poor | server | 100 ms | 91.80% | 5.842% | 0.000% | 99.8%, 4.83 / 37.21 s | 100.0%, 2.40 / 9.75 s | 100.0%, 2.16 / 6.61 s | 100.0%, 1.39 / 4.72 s |

</details>

<details>
<summary>Window sizes (client timing, 20 ms tolerance)</summary>

| profile | reorder window | honest FPR | honest shots rejected | fire 1.1x | fire 1.3x | fire 1.5x | fire 2x |
|---|---|---|---|---|---|---|---|
| LAN | off | 0 (<0.15%) | 0.001% | 100.0%, 5.74 / 13.52 s | 100.0%, 2.39 / 5.98 s | 100.0%, 1.69 / 4.82 s | 100.0%, 1.44 / 4.51 s |
| LAN | 0.25 s | 0 (<0.15%) | 0.000% | 100.0%, 5.74 / 13.52 s | 100.0%, 2.39 / 5.98 s | 100.0%, 1.69 / 4.82 s | 100.0%, 1.44 / 4.51 s |
| LAN | 0.5 s | 0 (<0.15%) | 0.000% | 100.0%, 5.74 / 13.52 s | 100.0%, 2.39 / 5.98 s | 100.0%, 1.69 / 4.82 s | 100.0%, 1.44 / 4.51 s |
| LAN | 1 s | 0 (<0.15%) | 0.000% | 100.0%, 5.74 / 13.52 s | 100.0%, 2.39 / 5.98 s | 100.0%, 1.69 / 4.82 s | 100.0%, 1.44 / 4.51 s |
| LAN | 2 s | 0 (<0.15%) | 0.000% | 100.0%, 5.74 / 13.52 s | 100.0%, 2.39 / 5.98 s | 100.0%, 1.69 / 4.82 s | 100.0%, 1.44 / 4.51 s |
| good | off | 0 (<0.15%) | 0.203% | 100.0%, 5.72 / 13.98 s | 100.0%, 2.46 / 6.31 s | 100.0%, 1.87 / 5.18 s | 100.0%, 1.58 / 4.53 s |
| good | 0.25 s | 0 (<0.15%) | 0.018% | 100.0%, 5.69 / 13.75 s | 100.0%, 2.46 / 6.12 s | 100.0%, 1.87 / 5.16 s | 100.0%, 1.58 / 4.50 s |
| good | 0.5 s | 0 (<0.15%) | 0.002% | 100.0%, 5.69 / 13.75 s | 100.0%, 2.46 / 6.09 s | 100.0%, 1.87 / 5.16 s | 100.0%, 1.58 / 4.50 s |
| good | 1 s | 0 (<0.15%) | 0.000% | 100.0%, 5.67 / 13.75 s | 100.0%, 2.46 / 6.09 s | 100.0%, 1.87 / 5.16 s | 100.0%, 1.58 / 4.50 s |
| good | 2 s | 0 (<0.15%) | 0.000% | 100.0%, 5.67 / 13.75 s | 100.0%, 2.46 / 6.09 s | 100.0%, 1.87 / 5.16 s | 100.0%, 1.58 / 4.50 s |
| typical | off | 0 (<0.15%) | 2.169% | 100.0%, 5.92 / 14.64 s | 100.0%, 2.55 / 6.23 s | 100.0%, 1.93 / 5.39 s | 100.0%, 1.84 / 4.55 s |
| typical | 0.25 s | 0 (<0.15%) | 0.600% | 100.0%, 5.48 / 14.16 s | 100.0%, 2.49 / 5.96 s | 100.0%, 1.89 / 5.25 s | 100.0%, 1.83 / 4.45 s |
| typical | 0.5 s | 0 (<0.15%) | 0.184% | 100.0%, 5.35 / 13.90 s | 100.0%, 2.49 / 5.95 s | 100.0%, 1.88 / 5.25 s | 100.0%, 1.82 / 4.44 s |
| typical | 1 s | 0 (<0.15%) | 0.011% | 100.0%, 5.32 / 13.66 s | 100.0%, 2.49 / 5.95 s | 100.0%, 1.88 / 5.25 s | 100.0%, 1.82 / 4.44 s |
| typical | 2 s | 0 (<0.15%) | 0.000% | 100.0%, 5.32 / 13.66 s | 100.0%, 2.49 / 5.95 s | 100.0%, 1.88 / 5.25 s | 100.0%, 1.82 / 4.44 s |
| poor | off | 0 (<0.15%) | 10.811% | 100.0%, 9.26 / 22.42 s | 100.0%, 2.97 / 7.27 s | 100.0%, 2.41 / 6.05 s | 100.0%, 1.91 / 5.16 s |
| poor | 0.25 s | 0 (<0.15%) | 6.485% | 100.0%, 7.43 / 17.62 s | 100.0%, 2.75 / 6.02 s | 100.0%, 2.22 / 5.67 s | 100.0%, 1.75 / 4.86 s |
| poor | 0.5 s | 0 (<0.15%) | 3.486% | 100.0%, 5.75 / 13.22 s | 100.0%, 2.65 / 6.01 s | 100.0%, 2.18 / 5.54 s | 100.0%, 1.70 / 4.81 s |
| poor | 1 s | 0 (<0.15%) | 1.028% | 100.0%, 5.45 / 12.95 s | 100.0%, 2.65 / 5.97 s | 100.0%, 2.18 / 5.54 s | 100.0%, 1.70 / 4.81 s |
| poor | 2 s | 0 (<0.15%) | 0.149% | 100.0%, 5.28 / 12.82 s | 100.0%, 2.65 / 5.97 s | 100.0%, 2.18 / 5.54 s | 100.0%, 1.70 / 4.81 s |

</details>

In client mode the tolerance only has to cover timestamp noise, so honest
FPR is 0 on every profile, with or without the window; 20 ms catches 1.1x
rapid fire, 100 ms does not. Server-receive timing needs a tolerance above
the jitter and spikes of the connection: with 20-50 ms it flags most honest
players on the typical and poor profiles, and in those rows the detection
numbers are inflated by the same false alarms.

## Guarantees

- No heap allocation, no global mutable state, no I/O; you own the config
  and state structs. Thread-compatible: one state per player, different
  players may be updated on different threads.
- Total: every update function accepts any input (NaN, infinities, huge
  values, reordered or duplicated packets) without crashing or producing a
  non-finite score; invalid input is reported as `MC_REASON_INVALID_INPUT`
  and leaves the state untouched. Loading a snapshot accepts any bytes and
  either rejects them or gives a state within the same limits. Checked by two
  libFuzzer targets (updates for 120 s and snapshots for 60 s per CI run),
  seeded smoke runs of both on every compiler, and an ASan/UBSan build of the
  whole test suite.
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

### Optional single-header build

To generate a standalone C99 header from the current source (no library build
or Python required), run:

```sh
cmake -DOUTPUT=build/movecheck_single.h -P cmake/Amalgamate.cmake
```

Copy `build/movecheck_single.h` into your project. In exactly one C translation
unit define the implementation macro before including it:

```c
#define MOVECHECK_IMPLEMENTATION
#include "movecheck_single.h"
```

In the other source files, use only `#include "movecheck_single.h"`. Do not
also compile `src/*.c` or link a separate movecheck library. Use the same
floating-point flags as the regular build (`-ffp-contract=off` with GCC and
Clang, no fast-math); link `-lm` on Unix systems that need it. C++ callers can
include the declarations and link the C99 implementation translation unit.
The generated header contains the MIT licence and is regenerated and
compiled in the normal CTest build so it stays in sync with the sources.

### Installed CMake and pkg-config packages

To install the headers and library after building, run
`cmake --install build --prefix /your/prefix` (add `--config Release` for
multi-config generators). Set `CMAKE_PREFIX_PATH` to that prefix in a consumer:

```cmake
find_package(movecheck 0.1 CONFIG REQUIRED)
target_link_libraries(your_target PRIVATE movecheck::movecheck)
```

For pkg-config, add the installed `lib/pkgconfig` directory (or the
corresponding multiarch directory) to `PKG_CONFIG_PATH` and use
`pkg-config --cflags --libs movecheck`; use `--static` for a static link.
`MOVECHECK_INSTALL` defaults to on for a standalone build and off when added
with `add_subdirectory`.

Options: `MOVECHECK_BUILD_TESTS`, `MOVECHECK_WERROR`,
`MOVECHECK_SANITIZE` (ASan+UBSan), `MOVECHECK_BUILD_FUZZ` (clang/libFuzzer),
`MOVECHECK_BUILD_TOOLS` (the `mcsim` simulator).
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
- `mc_rate` with client timestamps rejects honest actions that arrive after
  newer ones unless `reorder_window` is set. Even with it, an action more
  than `reorder_window` older than the newest one seen, or older than the 32
  newest accepted actions after the state has forgotten some, is still
  rejected (as stale, without debt).
- No real-traffic evaluation yet. The numbers in
  [Evaluation](#evaluation-synthetic-traces) come from synthetic traces.

## Status and roadmap

Done: `mc_clock` (with `mc_clock_resync`), `mc_move`, `mc_rate` (with a
reorder window for client timestamps); saving and loading state; unit and
property tests; fuzzing;
sanitizers; determinism test; CI on Linux/macOS/Windows; `mcsim`
evaluation simulator.

Not done yet (contributions welcome; *good first issue* ones are small):

- [#4](https://github.com/amandykovxd/movecheck/issues/4) C++11 wrapper header
- [#5](https://github.com/amandykovxd/movecheck/issues/5) CMake install, `find_package`, pkg-config
- [#6](https://github.com/amandykovxd/movecheck/issues/6) examples (quickstart, minimal UDP server)
- [#8](https://github.com/amandykovxd/movecheck/issues/8) design document with full derivations
- [#9](https://github.com/amandykovxd/movecheck/issues/9) Godot / Unreal integration snippets
- [#12](https://github.com/amandykovxd/movecheck/issues/12): fuzz corpus

## Further reading

- [Lag or speedhack? Telling them apart on the server with GCRA and a simulator](docs/blog/2026-12-21-lag-or-speedhack.md)

## License

MIT, see [LICENSE](LICENSE). Contributions welcome, see
[CONTRIBUTING.md](CONTRIBUTING.md); security reports, see [SECURITY.md](SECURITY.md).
