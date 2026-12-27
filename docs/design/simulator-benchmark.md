# Simulator release benchmark

Single-run comparison of `rgw-tiering-sim run` (C++ release build, GNU 13.3.0) against the Go
reference binary on a large synthetic workload.

## Workload

Derived from `algo/examples/experiment.mixed.json` and `algo/examples/synthetic/tiny.json`:

- `n_objects`: 100,000
- `n_days`: 20
- `total_reads_per_day`: 400,000
- `size_categories`: `1MiB` only (`1048576` bytes)
- `workers`: 4
- `alpha_grid`: 8 values, `refine_rounds`: 1, `cd.restarts`: 3, `cd.max_rounds`: 5
- `max_objects`: 100,000, `max_records`: 4,000,000

## Results

Both binaries ran once back-to-back on the same 6 CPUs (release build, `-ffp-contract=off`).

| Implementation | Wall time | Peak RSS | Output files |
|---|---:|---:|---:|
| Go | 20.6 s | 263,008 KiB | 19 |
| C++ | 10.2 s | 76,448 KiB | 19 |

C++ finishes in about half the wall time and under 30% of the peak resident memory of Go.

## Output comparison

All 19 output files are present on both sides. The only differences are the documented format
differences:

- `trace/trace.csv.gz`: different deflate byte streams with identical uncompressed CSV bytes
  (see [ADR 0003](../adr/0003-trace-gzip-compression.md)).
- `manifest.json`, `report.md`, and `logs/report.log`: `manifest/v4` replaces `go_version` with
  `compiler` and drops `agentsnap_snapshot`, and `report.md` records `Compiler` instead of
  `Go Version` (see [ADR 0007](../adr/0007-simulator-manifest-v4.md)), plus revision/VCS metadata.
- `trace/trace.meta.json`, `logs/gen.log`, `manifest.json`, and `report.md`: SHA-256 of the
  compressed `trace.csv.gz` file, plus the `trace_meta` SHA-256 in `manifest.json` and `report.md`
  (because `trace.meta.json` embeds the compressed trace digest).

Every category artifact (`opt.json`, `sweep.json`, `full.json`, `proposal.json`,
`proposed_policy.json`, `recency.json`), `trace_summary.json`, `payback.json`, and all category
logs match byte for byte.
