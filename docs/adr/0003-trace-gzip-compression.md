# 0003. Trace gzip compression differs from Go

Status: accepted

## Context

The offline simulator writes synthetic traces as `trace.csv.gz` with a matching `trace.meta.json`
that records `trace_sha256` over the compressed `.gz` file. The Go version compresses with Go's
standard `compress/gzip`; the C++ version compresses with `zlib`.

The two deflate implementations produce different compressed byte streams for identical input, even
at default compression settings and with identical headers.

## Decision

The gzip bytes produced by C++ are not required to match Go's gzip bytes, so `trace_sha256` in
`trace.meta.json` differs between Go and C++ for the same trace content.

Originally, the uncompressed CSV generated from the same config and seed was required to be
byte-identical to Go. After switching to `std::mt19937_64` and standard `<random>` distributions
([ADR 0010](0010-native-math-and-random.md)), identical traces are no longer guaranteed for the
same seed; cross-version comparisons use one shared trace file instead.

Both implementations keep the gzip header deterministic: zero modification time, empty filename,
empty comment, no extra field, and OS byte `255`.

Both implementations read each other's `.csv.gz` and `trace.meta.json` files. The reader verifies
`trace_sha256` against the `.gz` file alongside `trace.meta.json` and parses generated CSV
identically. The C++ reader rejects raw lines (including trailing carriage returns) longer than the
per-row limit plus 2 bytes.

## Out-of-range distribution samples

For extreme synthetic configs (for example, `total_reads_per_day: 1e30` in Poisson sampling or
`burst_len_mean: 1e20` where `1 - 1/mean` rounds to `1.0` in geometric sampling), Go's float-to-int
conversion produces CPU-dependent wrapped values before reaching the `uint32` limit check. In C++
such conversions are undefined behavior, so `sample_poisson` and `sample_geometric` return
`ErrorKind::kInvalid` before converting. Since switching to `std::poisson_distribution`
([ADR 0010](0010-native-math-and-random.md)), `sample_poisson` also rejects means above
`UINT32_MAX` (and below `2^63`) before drawing. Means at or below `UINT32_MAX` whose draw plus the
initial PUT overflows `uint32_t` still reach the existing `exceeds uint32 max` daily count check.
