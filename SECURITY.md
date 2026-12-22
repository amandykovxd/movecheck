# Security policy

## Supported versions

movecheck is pre-1.0. Only the latest release on `main` receives fixes.

## Reporting a vulnerability

Please report security issues privately through GitHub's
[private vulnerability reporting](https://github.com/amandykovxd/movecheck/security/advisories/new)
rather than a public issue.

In scope:

- memory-safety bugs, crashes, hangs, or non-finite scores reachable from
  client-controlled inputs (timestamps, positions, state indices, action
  times), or from the bytes given to `*_state_deserialize`, with a config that
  passes `*_config_validate`;
- inputs that make a checker accept behaviour it is documented to flag
  (for example a way to gain unbounded time credit, or move arbitrarily far
  without a teleport verdict) — i.e. a bypass of a documented bound;
- a snapshot that loads although `movecheck.h` says it is rejected.

Out of scope: cheats that the README's threat model already lists as not
detectable by server-side checks (aimbots, wallhacks, ESP, input automation
within legal limits), false positives caused by network conditions
outside the documented bounds (these are normal bugs/issues), and changes to
a snapshot that `movecheck.h` says loading can't notice (snapshots are not
authenticated; add a MAC).

Please include a minimal input sequence (a fuzz crash file or a small C
snippet) and the config. I aim to acknowledge reports within 7 days.
