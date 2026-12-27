# RGW Tiering Algorithm Simulator (`rgw-tiering-sim`)

Offline trace simulator and policy parameter search for RGW Intelligent Tiering. It shares scoring
and policy code with `agent` through `core` and has no Ceph dependency.

## Build and test

```sh
cmake --preset debug && cmake --build --preset debug && ctest --preset debug
```

The simulator binary is written to `<build>/algo/rgw-tiering-sim`. To run the full example suite
against Go hashes in release mode, configure with `-DTIERING_SWEEP_GOLDENS=ON`, build, and run
`ctest --preset release -R SweepGoldens`.

## Subcommands

```sh
rgw-tiering-sim gen      --config <synthetic.json> --out-dir <dir>
rgw-tiering-sim opt      --experiment <exp.json> --category <name> --out <opt.json> [--trace <trace>]
rgw-tiering-sim sweep    --experiment <exp.json> --category <name> --opt <opt.json> --out <sweep.json> [--trace <trace>]
rgw-tiering-sim simulate --experiment <exp.json> --category <name> --sweep <sweep.json> --opt <opt.json> --out <full.json> [--trace <trace>]
rgw-tiering-sim propose  --experiment <exp.json> --category <name> --full <full.json> --out-dir <dir>
rgw-tiering-sim recency  --experiment <exp.json> --category <name> --opt <opt.json> --out <recency.json> [--trace <trace>] [--idle-days 30,90] [--min-size-bytes 131072]
rgw-tiering-sim report   --run-dir <dir> --out <report.md>
rgw-tiering-sim run      --experiment <exp.json> --out-dir <dir> [--run-id <id>] [--recency-idle-days 30,90] [--recency-min-size-bytes 131072]
```

Summary lines and errors go to stderr; every error exits with code 1. `run` requires an empty or
non-existent `--out-dir` and writes files atomically. `--trace` overrides the experiment's trace
path for `opt`, `sweep`, `simulate`, and `recency`.

## Pipeline steps

1. `gen` creates deterministic synthetic daily count traces (`trace.csv.gz` and `trace.meta.json`).
2. `opt` computes the offline Viterbi lower bound per size category.
3. `sweep` searches EWMA decay `alpha` and threshold vectors `theta` with coordinate descent.
4. `simulate` replays the baseline and sweep winners with full agent scheduling semantics.
5. `propose` selects the winning feasible policy and writes `proposal.json` and, when feasible,
   `proposed_policy.json`.
6. `recency` replays a fixed idle-days baseline (`30,90` days, minimum size `131072` bytes).
7. `report` cross-checks a run directory and renders `report.md`.
8. `run` executes steps 2 through 7 (plus step 1 when the experiment uses `generator_config`)
   across all size categories.

## Run directory layout

```text
manifest.json
trace/trace.csv.gz  trace/trace.meta.json    (when generated via generator_config)
trace_summary.json  payback.json
categories/<name>/{opt,sweep,full,proposal,recency}.json [proposed_policy.json]
report.md
[logs/gen.log]  logs/<name>/{opt,sweep,simulate,propose,recency}.log  logs/report.log
```

## Further documentation

- Architecture overview: [`docs/design/architecture.md`](../docs/design/architecture.md)
- Simulator design: [`docs/design/simulator.md`](../docs/design/simulator.md)
- Release benchmark against Go: [`docs/design/simulator-benchmark.md`](../docs/design/simulator-benchmark.md)
- Trace compression differences: [`docs/adr/0003-trace-gzip-compression.md`](../docs/adr/0003-trace-gzip-compression.md)
- Manifest v4 format: [`docs/adr/0007-simulator-manifest-v4.md`](../docs/adr/0007-simulator-manifest-v4.md)
