# Offline simulator (`rgw-tiering-sim`)

`rgw-tiering-sim` evaluates tiering policies offline against daily access count traces, searching
for EWMA parameters before deploying them to the live [`agent`](agent.md). It has no Ceph
dependency and shares scoring and policy logic with the agent through `core`. For subcommands and
directory layout, see [`algo/README.md`](../../algo/README.md).

## Data flow

```mermaid
flowchart LR
    gen["gen (optional)<br/>gen.cc"] --> tr["trace.csv(.gz)<br/>trace.meta.json"]
    tr --> agg["aggregate<br/>aggregate.cc"]
    agg --> opt["opt<br/>viterbi.cc"]
    agg --> sw["sweep (Layer A)<br/>fast_sweep.cc"]
    opt --> sw
    sw --> sim["simulate (Layer B)<br/>fullsim.cc"]
    opt --> sim
    sim --> prop["propose<br/>report_small.cc"]
    agg --> rec["recency<br/>recency.cc"]
    opt --> rec
    prop --> rep["report<br/>report_markdown.cc"]
    rec --> rep
```

Each declared size category is evaluated independently over the same count trace, assigning every
object that category's byte size (`algo/src/aggregate.cc`). That isolates size-dependent move and
payback costs from access patterns. `run` validates both the raw and cleaned `--out-dir` paths
before writing. Directories are created with mode `0755`, generated traces and metadata with
`0666`, logs with `0644`, and JSON artifacts and `report.md` with `0600` (all minus `umask`).
Each generated trace file is renamed into place separately, so a failure on the second rename can
leave the compressed trace published alone.

## Shared code vs. simulated differences

Both the simulator and `agent` link the EWMA update, decision, and next-evaluation-day logic from
`core` (see [scoring](scoring.md)). The simulator intentionally simplifies live behavior:

- **Idealized snapshot.** Every evaluated snapshot has a valid ID tag and is marked current, which
  disables the untagged and noncurrent-null guards; the minimum-size guard still applies.
- **No extra first-evaluation decay.** A job with no durable state starts at one elapsed day
  without decaying back to an older schedule day, so delayed hints do not cool a newly active
  object early (see [scoring limits](scoring.md#known-limits)).
- **Immediate transitions.** Moves succeed on the evaluation day with no leases, pending state,
  retries, or cross-day open-counter ingestion.

## Lower bound (`algo/src/viterbi.cc`)

`opt` computes the offline Viterbi dynamic programming optimum over known future accesses on the
train, test, and full windows independently. Iterating upward breaks cost ties toward the smallest
tier index. An object created strictly before a window starts may pick its starting tier without
paying a move cost; otherwise it pays from the initial tier. This lower bound supplies
`ratio_to_opt` without committing to any threshold heuristic.

## Sweep and pruning (`algo/src/fast_sweep.cc`, `fast_descent.cc`)

Layer A evaluates a fixed discrete grid of score thresholds using precomputed per-alpha bucket
tables so candidate scoring avoids re-running day loops. It updates each object's score daily even
when read counts are zero, charges each day from the previous day's score, and carries score
history across the train/test split:

- **Exhaustive search (`T = 2, 3`) with pruning.** Threshold vectors are visited in lexicographic
  order. The sweep rejects any non-finite or non-strictly-increasing grid up front because
  equal-cost pruning relies on that order. Training metrics are still scored for every point; once
  `k_per_alpha` candidates are retained, a point whose training cost is already at least the best
  unconstrained cost and whose rank cannot beat the worst retained candidate is skipped without
  building its ID or test metrics. Because alpha and minimum size are fixed during the search,
  earlier threshold vectors win ties.
- **Coordinate descent (`T >= 4`).** Each coordinate slice scans transition pairs once into a
  difference array and builds a prefix sum to score all valid grid points along that coordinate in
  `O(K)`. Pair order is preserved within each difference-array entry only; the prefix sum and
  summing fixed tiers ahead of the two varying tiers can round differently from direct scoring,
  which can change a coordinate choice. Only distinct restart endpoints are fully rescored against
  the tables afterwards.
- **Refinement and ranking.** The first refinement round refines the top `refine_top` coarse
  winners; each later round ranks the best candidate of every alpha tested so far (including
  refined alphas) and places logarithmically spaced points between neighbors in the merged list.
  Candidates rank feasible before infeasible, then by lower violation among infeasible candidates,
  lower train cost, smaller alpha, lexicographically smaller thresholds, and smaller minimum size.
  Each kept winner and the best unconstrained candidate are checked against direct evaluation
  within `1e-9` relative error on total, storage, access, move, mean latency, and shared cold-ratio
  entries (other fields and ratio vector lengths are not compared).

## Full simulation (`algo/src/fullsim.cc`, `fullsim_results.cc`)

Layer B replays the baseline (preserving the base policy's minimum object size) and deduplicated
`top_k` sweep winners (with minimum size `0`) day by day using the shared `core` rules. Each day
drains entries scheduled strictly before that day, sorted by object index and deduplicated,
evaluates each due object before that day's accesses, then applies accesses and schedules new
hints. Creation alone schedules nothing, so an object with no accesses remains in its initial tier.
The simulation step records Layer A vs. Layer B deltas and feasibility on both windows, `propose`
selects the winner using the same ranking without consulting test metrics, and `recency` replays a
fixed idle-day baseline independently.

## Determinism

- **Random source.** Synthetic generation and coordinate descent use `std::mt19937_64` and standard
  `<random>` distributions (see [ADR 0010](../adr/0010-native-math-and-random.md)). Generation
  seeds one generator per object from `(seed, object index)` via `std::seed_seq` and runs on a
  single thread (libstdc++'s `std::poisson_distribution` calls `lgamma`, which writes global state).
  Identical traces are no longer guaranteed for the same seed across Go or different C++ standard
  libraries, so cross-version comparisons pass a shared trace file; for 4 or more tiers, use one
  coordinate-descent restart to isolate math differences.
- **Floating-point reproducibility.** `cmake/options.cmake` compiles with `-ffp-contract=off` and
  math calls use standard `<cmath>` routines (see [ADR 0010](../adr/0010-native-math-and-random.md)).
- **Workers and order.** Sorted alphas run across up to `workers` threads into indexed slots; on
  error the sweep stops dispatching and waits for earlier jobs so the first error is deterministic,
  and batches merge in sorted alpha order. Full simulation evaluates candidates sequentially over a
  preprocessed dataset and processes due objects in ascending index.
- **Compressed traces.** Both Go and C++ write deterministic gzip headers and read each other's
  `.csv.gz` and `trace.meta.json` files (see [ADR 0003](../adr/0003-trace-gzip-compression.md)).

## Files and schemas

| File | Schema | Produced by |
|---|---|---|
| `experiment.json` | `rgw-tiering-algo/experiment/v3` | Input (`config.h`) |
| `synthetic.json` | `rgw-tiering-algo/synthetic/v3` | Input (`gen.h`) |
| `cost.json` | `rgw-tiering-algo/cost/v1` | Input (`cost.h`) |
| `trace.csv(.gz)`, `trace.meta.json` | `rgw-tiering-algo/trace/v2` | `gen` / Input (`trace.h`) |
| `manifest.json` | `rgw-tiering-algo/manifest/v4` | `run` ([ADR 0007](../adr/0007-simulator-manifest-v4.md)) |
| `trace_summary.json`, `payback.json` | `trace_summary/v2`, `payback/v2` | `run` (`artifact.h`) |
| `opt.json`, `sweep.json`, `full.json` | `opt/v3`, `sweep/v3`, `full/v3` | Steps / `run` (`artifact.h`) |
| `proposal.json`, `recency.json` | `proposal/v2`, `recency/v1` | Steps / `run` (`artifact.h`) |

All artifact prefixes above live under `rgw-tiering-algo/`. `proposed_policy.json` is written only
when status is `FEASIBLE`.

## Limits

- `size_categories`: 1..16 entries, size in `[1, 2^53]` bytes (`config.h`, `config.cc`).
- `workers`: 1..64 (`config.h`); `theta_grid.max_points` must be at least 2 (even for three tiers),
  while the actual grid after adding extra and policy thresholds is capped at 2048 points for
  three-tier exhaustive search (`config.cc`, `fast_grid.cc`, `fast_sweep.cc`).
- `gen`: up to 10,000,000 objects (`gen.cc`); `n_days`: 1..100,000 (`trace.h`, `trace.cc`).
- `recency`: `idle_days` strictly increasing in `[2, 36500]` with length `n_tiers - 1`
  (`recency.cc`).
- `max_records`: checked before building tables against twice the number of eligible object-days in
  `[max(create_day + 1, train_start), min(end_day, windows.end))`; creation days and undersized
  objects contribute zero (`fast_tables.cc`).

## Performance

See [`docs/design/simulator-benchmark.md`](simulator-benchmark.md) for a 100,000-object release
comparison against Go (wall time, peak RSS, and file-by-file diff summary).
