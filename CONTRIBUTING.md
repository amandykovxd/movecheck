# Contributing

Thanks for considering a contribution. Issues labeled
[`good first issue`](https://github.com/amandykovxd/movecheck/labels/good%20first%20issue)
are scoped to be approachable.

## Build and test

```sh
cmake -S . -B build -DMOVECHECK_WERROR=ON
cmake --build build
ctest --test-dir build --output-on-failure
```

Sanitizers (GCC/Clang):

```sh
cmake -S . -B build-san -DCMAKE_BUILD_TYPE=Debug -DMOVECHECK_SANITIZE=ON
cmake --build build-san && ctest --test-dir build-san --output-on-failure
```

Fuzzing (clang with libFuzzer; on macOS use Homebrew `llvm`, Apple clang
does not ship libFuzzer):

```sh
CC=clang cmake -S . -B build-fuzz -DMOVECHECK_BUILD_FUZZ=ON -DMOVECHECK_BUILD_TESTS=OFF
cmake --build build-fuzz
./build-fuzz/fuzz/fuzz_update -max_total_time=300 corpus/
./build-fuzz/fuzz/fuzz_deserialize -max_total_time=300 corpus-deserialize/
```

Without libFuzzer, `fuzz_smoke [iterations] [seed]` runs `fuzz_update` with
random inputs, and `fuzz_smoke crash-file...` replays files.
`fuzz_deserialize_smoke` does the same for `fuzz_deserialize`.

## Rules for changes to the library (`src/`, `include/`)

- C99, no heap allocation, no global mutable state, no I/O.
- Every update function must stay total: any input (NaN, inf, huge values,
  reordering) must neither crash nor produce a non-finite score. Add new
  state fields to the fuzz target's invariant checks.
- A new state field also belongs in the checker's snapshot: in `*_layout()`,
  `*_state_valid()` and the layout comment in `movecheck.h`. That changes the
  layout, so raise its version byte and update the golden bytes in
  `tests/test_snapshot.c`.
- Only `+ - * /`, comparisons and `sqrt` in floating-point code, so results
  stay bit-reproducible. If you change behaviour on purpose, update
  `EXPECTED_HASH` in `tests/test_determinism.c` and explain why in the PR.
- New checks need: a unit test for the detection, a property test for "no
  false positives under stated conditions", and a CHANGELOG entry under
  `[Unreleased]`.
- Warnings are errors in CI (`-Wall -Wextra -Wpedantic`, MSVC `/W4`).

## Style

4-space indentation, `snake_case`, `mc_` prefix for public symbols, braces on
the same line except for function definitions. Keep comments about *why*.
