# Changelog

All notable changes to this project are documented here. The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/) and the project uses
[Semantic Versioning](https://semver.org/) (pre-1.0: minor versions may break
the API).

## [Unreleased]

### Added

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

### Changed

- `mc_move_set_position` now takes the config and ignores coordinates
  outside `max_coord`. Found by fuzzing: a huge reference position could
  overflow the velocity estimate.
