# 0003. Trace gzip compression differs from Go

Status: accepted

## Context

The offline simulator writes synthetic traces as `trace.csv.gz` with a matching `trace.meta.json`
that records `trace_sha256` over the compressed `.gz` file. The Go version compresses with Go's
standard `compress/gzip`; the C++ version compresses with `zlib`.

The two deflate implementations produce different compressed byte streams for identical input, even
at default compression settings and with identical headers.

## Decision

The uncompressed CSV generated from the same config and seed must be byte-identical to Go. The
gzip bytes produced by C++ are not required to match Go's gzip bytes, so `trace_sha256` in
`trace.meta.json` also differs between Go and C++ for the same generated trace.

Both implementations keep the gzip header deterministic: zero modification time, empty filename,
empty comment, no extra field, and OS byte `255`.

Both implementations read each other's `.csv.gz` and `trace.meta.json` files because the reader
verifies `trace_sha256` against the `.gz` file alongside `trace.meta.json` and parses the
uncompressed CSV identically. The C++ reader also caps each raw line (including trailing carriage
returns) at the per-row limit plus 2 bytes before appending it to its buffer.

## Out-of-range distribution samples

For extreme synthetic configs (for example, `total_reads_per_day: 1e30` in Poisson sampling or
`burst_len_mean: 1e20` where `1 - 1/mean` rounds to `1.0` in geometric sampling), Go's float-to-int
conversion produces CPU-dependent wrapped values before reaching the `uint32` limit check. In C++
such conversions are undefined behavior, so `sample_poisson` and `sample_geometric` return
`ErrorKind::kInvalid` before converting. Large values that fit in `int64_t` still reach the existing
`exceeds uint32 max` check.
