# Changelog

All notable changes to this project are documented here. The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/) and the project uses
[Semantic Versioning](https://semver.org/) (pre-1.0: minor versions may break
the API).

## [Unreleased]

### Added

- Installable CMake (`movecheck::movecheck`) and pkg-config packages for downstream consumers.
- Optional CMake-generated `movecheck_single.h` for one-file C99 integration,
  with an embedded MIT licence and a standalone two-translation-unit CTest (#13).
- `mc_clock`: speedhack / clock-drift detection with a bounded time-credit
  bucket, reason codes, continuous score and an informational clock-rate
  estimate.
- `mc_move`: movement validation with per-state speed limits (signed
  buckets), teleport detection, vertical limits, optional acceleration limit,
  state-change grace, and engine hooks for ground distance (jump height,
  hover) and segment collision (noclip).
- `mc_rate`: action cadence (fire rate) validation using GCRA with a jitter
  tolerance and a leaky violation budget.
- Unit and property tests (CTest), CI on Linux (gcc, clang), macOS (clang)
  and Windows (MSVC).
- `mc_clock_resync`: refills the time-credit bucket and re-anchors the
  clock checker after the server has corrected a client's clock, so an
  honest client is judged from scratch instead of staying in VIOLATION for
  up to `credit_cap / drift_tolerance` seconds. New `resyncs` counter in
  `mc_clock_state` (#11).
- `tools/mcsim`: seeded evaluation simulator reporting false positive rate,
  detection rate and time to detect for all three checkers over synthetic
  network profiles; measured results are in the README (#7).
- libFuzzer target for all update functions with invariant checks, a
  `fuzz_smoke` CTest that runs it on every compiler, an ASan/UBSan build
  option (`MOVECHECK_SANITIZE`), and a cross-platform determinism test.
- `mc_rate`: opt-in reorder window for client timestamps. With
  `reorder_window` > 0, an action that arrives after newer ones is no longer
  rejected as stale if it is at most `reorder_window` seconds older than the
  newest action seen: it is checked against the accepted actions on both
  sides of it, which the state remembers (the `MC_RATE_HISTORY` = 32 newest;
  an action older than all of them stays stale once some were forgotten).
  Whatever the arrival order, the accepted actions conform to the rate; one
  that doesn't fit is rejected and charged like an early action. The
  default, 0, keeps the old behaviour, and actions in order get the same
  results either way. New `reordered` counter in `mc_rate_state`. In
  `mcsim`, a 1 s window cuts honest shots rejected on the poor profile from
  10.8% to 1.0% without slowing detection (#10).
- `mc_clock_state_serialize`, `mc_move_state_serialize`,
  `mc_rate_state_serialize` and the matching `_deserialize` and
  `_serialized_size`: save a checker's state in a fixed, versioned byte
  layout (94, 170, and 82 to 338 bytes) and load it again, for example on
  another server. Loading rejects anything a checker with the given config
  can't be in and then leaves the output untouched. Snapshots are not
  authenticated: add a MAC if they pass through anything you don't trust.
  New `fuzz_deserialize` libFuzzer target (#14).

### Changed

- `mc_move_set_position` now takes the config and ignores coordinates
  outside `max_coord`. Found by fuzzing: a huge reference position could
  overflow the velocity estimate.
- `mc_rate_state` holds the reorder history and is larger (336 bytes
  instead of 56 on 64-bit platforms); `mc_rate_config` has the new
  `reorder_window` field, set by `mc_rate_config_default`.
