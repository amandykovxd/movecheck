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

## Rules for changes to the library (`src/`, `include/`)

- C99, no heap allocation, no global mutable state, no I/O.
- Every update function must stay total: any input (NaN, inf, huge values,
  reordering) must neither crash nor produce a non-finite score.
- Only `+ - * /`, comparisons and `sqrt` in floating-point code, so results
  stay reproducible across platforms.
- New checks need: a unit test for the detection, a property test for "no
  false positives under stated conditions", and a CHANGELOG entry under
  `[Unreleased]`.
- Warnings are errors in CI (`-Wall -Wextra -Wpedantic`, MSVC `/W4`).

## Style

4-space indentation, `snake_case`, `mc_` prefix for public symbols, braces on
the same line except for function definitions. Keep comments about *why*.
