# 0010. Use native `<cmath>` and `<random>` instead of Go math and random ports

Status: accepted

## Context

`core` and `algo` previously carried ports of Go's `math` routines (`core/src/go_math.cc`) and
`math/rand/v2` PCG and normal generators (`algo/src/go_rand.cc`) to reproduce Go's exact floating-
point bits and synthetic trace sequences.

Keeping those ports had real costs:

- `core/src/go_math.cc` and `algo/src/go_rand.cc` duplicated standard library functionality with
  platform-specific polynomial tables and assembly translations tied to one Go release (go1.26.6,
  linux/amd64).
- Go's `math.Pow` is less accurate than `libm`/`std::pow` on extreme inputs: measured up to
  2118 ULP off up to `k = 3650` (and `3.89e-11` off on the large-`k` EWMA stress vectors,
  `3.5e-6` off on subnormal `pow` stress vectors), whereas `std::pow` is off by at most 1 ULP up
  to `k = 3650` and matches exact arithmetic on those stress vectors. No threshold decision changed
  across 5.3 million random scores.
- JSON and log formatting parity (`core/src/go_json.cc`) is still useful for operators and tools,
  so `go_json` is unaffected.

## Decision

Remove `core/src/go_math.cc`, `core/include/tiering/go_math.h`, `algo/src/go_rand.cc`, and
`algo/include/tiering/algo/go_rand.h` along with their tests.

- Call `std::pow`, `std::log`, `std::log1p`, and `std::exp` directly from `<cmath>` without
  wrapper functions.
- Keep `-ffp-contract=off` in `cmake/options.cmake` to disable fused multiply-add contraction.
  It does not prevent other compiler, optimization, or `libm` differences across CPUs.
- Use `std::mt19937_64` and standard `<random>` distributions (`uniform_real_distribution`,
  `discrete_distribution`, `geometric_distribution`, `lognormal_distribution`,
  `poisson_distribution`, `uniform_int_distribution`, and `std::shuffle`).
  - Synthetic trace generation seeds one `std::mt19937_64` per object from `(seed, object index)`
    through `std::seed_seq`, so each object's draws do not depend on the other objects.
  - Coordinate descent seeds `std::mt19937_64` from `(seed, bits of alpha)` through `std::seed_seq`.
  - Trace generation stays single-threaded because libstdc++'s `std::poisson_distribution` calls
    `lgamma`, which writes the global `signgam`.
  - `sample_poisson` rejects non-finite means, means `>= 2^63`, and means above `uint32` max before
    sampling. `sample_geometric` shifts `std::geometric_distribution` from `{0, 1, ...}` to
    `{1, 2, ...}` and keeps the existing precision-loss check.
  - `sample_lognormal` returns `std::exp(mu)` when `sigma == 0`.
- Keep `core/src/go_json.cc` unchanged so logs and JSON formatting remain identical to Go.

## Consequences

- **Identical synthetic traces are no longer guaranteed.** The same generator config and seed can
  produce a different trace than Go or under another C++ standard library implementation.
- **Compare versions on a shared trace file.** Cross-version checks between C++ and Go pass the
  same `trace.csv.gz` (for example via `--trace`) rather than regenerating from a seed. For 4 or
  more tiers, the randomized restarts of coordinate descent also differ from Go because of the
  different RNG and shuffle, so another candidate can win on the same trace; use one restart to
  isolate math differences.
- **Scores can differ in the last digits.** EWMA scores and derived floating-point values (such as
  geometric `theta_grid` points) can differ from Go in the last digits. A grid config whose point
  budget is met exactly can be rejected or get an extra value close to the end.
- **Golden tolerances.** Wire, OMAP, and JSON formatting vectors match byte for byte. EWMA fixture
  vectors match within `1e-13` up to 100000 days and `5e-11` above. Tiny sweep JSON comparisons
  use `1e-14` relative tolerance on fractional numbers. Candidate `id` strings must equal
  `format_candidate_id` of the candidate's own fields, and `theta_star_id` must match the candidate
  at the same index as in Go's file. All other fields, ordering, feasibility, and integer counts
  match exactly.
- **Stored state and wire formats unchanged.** Wire packets, OMAP formats, config keys, metric
  names, log fields, JSON schemas, and CLI commands are unchanged.
- **Earlier ADR updated.** This supersedes the uncompressed-CSV byte-identity requirement in
  [ADR 0003](0003-trace-gzip-compression.md).
