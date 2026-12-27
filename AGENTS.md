# Contributor guide

RGW Intelligent Tiering is a C++ system that tiers Ceph Object Gateway objects by access pattern.
The original Go version is the reference for behavior.

## Layout

| Directory | Contents |
|---|---|
| `core/` | Types, wire and OMAP codecs, EWMA, policy, config, logging. No Ceph dependency |
| `transitiond/` | Daemon linked with RGW internals; the only component that links them |
| `agent/` | Scheduler, worker, garbage collection and reconciler. Public `librados` only |
| `ingress/` | Receives access events and flushes counters. Public `librados` only |
| `sender/` | RGW Lua script and the C module that sends events |
| `algo/` | Offline simulator and policy search. No Ceph dependency |
| `bench/` | Benchmark orchestration and reports (Python) |
| `tests/` | Cluster tests shared by all components (Python, pytest) |
| `tools/` | Build and test-machine scripts |
| `docs/` | `design/` per component, `adr/` for decisions, plus configuration, protocol and operations |

Directories appear when their component starts. Unit tests live in `<component>/tests/`.

## Compatibility with the Go version

- Wire packets, OMAP formats, config keys, metric names, log fields and CLI commands stay identical.
  Record any deliberate difference in `docs/adr/`.
- Wire, OMAP, and JSON formatting golden vectors match byte for byte. EWMA vectors match within
  `1e-13` up to 100000 days and `5e-11` above. Tiny sweep JSON comparisons use `1e-14` relative
  tolerance on fractional numbers. See `docs/adr/0010-native-math-and-random.md`.
- Port the behavior, not the lines: use C++ idioms, keep module names.

## Code

- C++23 with GCC 13. Do not use `std::print`, modules or coroutines.
- Return `std::expected<T, Error>` for failures a caller handles. Exceptions only for programming
  errors and constructors that cannot succeed.
- Own threads with `std::jthread` and stop them through `std::stop_token`. Every queue is bounded.
- RAII for every resource. No raw `new` or `delete`, no detached threads, no global mutable state.
- Inject clocks, sleeps, random sources and stores so tests are deterministic.
- `algo` and `core` build with `-ffp-contract=off` (see `docs/adr/0010-native-math-and-random.md`).
- Formatting is `clang-format`; warnings are errors. `clang-tidy` must be clean for changed files.

## Tidiness

- Comments explain why, in plain English, for a reader who has only this repository. Never refer to
  plans, tasks, review rounds, chat sessions or internal test IDs.
- One responsibility per file. A file over about 500 lines of code needs a reason to stay whole.
  Blank lines and comments do not count: never pack code to stay under the limit.
- Separate the steps of a long function with blank lines. Comment every order of writes that matters,
  what a crash at that point leaves behind, and every error that is dropped on purpose.
- Test names describe behavior: `TEST(Worker, DropsTaskWhenDayChangesInLane)`.
- READMEs say what a component is and how to run it, within about 100 lines. Reference material goes
  in `docs/`. State each fact in one place and link to it.
- Shell only for thin wrappers. Test logic and anything with branching beyond that is Python.
- No dead code, commented-out code, or options nobody uses.

## Consistency rules that must survive any change

- State and schedule are separate RADOS objects and no transaction covers both. The order is: CAS
  state from generation G to G+1, insert the next schedule entry, then conditionally remove the old
  one. A crash between steps must leave work that the reconciler can find.
- Every state change is a compare-and-swap. Workers are idempotent, and duplicate jobs are safe.
- Tiering state never goes into S3 metadata, tags or RGW-managed objects.
- Transitions go through RGW SAL. Never write RGW manifests, bucket indexes or tails directly.
- An ETag or mtime match does not prove that an object is unchanged; RGW's ID tag is the fence.
- Access capture fails open: it must never block or fail an S3 request.

## Tests

```sh
cmake --preset debug && cmake --build --preset debug && ctest --preset debug
```

Presets `asan` and `tsan` must also pass for code with threads, sockets or parsing.
`tools/vm/remote-test.sh <host> <preset>` runs a preset on a test machine.
Report test results from command output and exit codes only. A skipped test is reported as skipped.

## Commits

- Conventional commits: `feat(agent): ...`, `fix(core): ...`. One finished change per commit; it
  builds and its tests pass.
- No AI co-author trailers.
- Never commit credentials, keyrings, `ceph.conf`, host names, internal addresses or build output.
- Code adapted from Ceph keeps its copyright notice and is listed in `NOTICE`.
