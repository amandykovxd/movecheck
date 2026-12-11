# movecheck

[![CI](https://github.com/amandykovxd/movecheck/actions/workflows/ci.yml/badge.svg)](https://github.com/amandykovxd/movecheck/actions/workflows/ci.yml)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)

Server-side movement and timing validation for multiplayer games, in plain C99.

Client-side anticheat can be bypassed; an authoritative server should still
sanity-check what clients *claim*. movecheck is a small, engine-agnostic
library you call on the server once per received input.

> Status: **early development.** The clock/speedhack checker is implemented
> and tested. Movement validation and action-rate limiting are next (see the
> issues). The API will change before 1.0.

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

## Building

```sh
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

## License

MIT, see [LICENSE](LICENSE). Contributions welcome, see
[CONTRIBUTING.md](CONTRIBUTING.md); security reports, see [SECURITY.md](SECURITY.md).
