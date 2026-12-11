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
