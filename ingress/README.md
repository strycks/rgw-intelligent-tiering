# rgw-tiering-ingress

`rgw-tiering-ingress` receives access-event datagrams from RGW over a Unix datagram socket,
aggregates per-object counts in memory, and flushes totals and schedule hints to RADOS OMAP using
compare-and-swap writes.

## Components

- `ControlCache` (`ingress/include/tiering/ingress/control_cache.h`): process-wide immutable cache
  for bucket control records with per-bucket singleflight coalescing, shared retry budgets, name
  repair, and negative caching for resharding, deleted, purged, and corrupt records.
- `Flusher` / `ChunkWriter` (`ingress/include/tiering/ingress/flusher.h`): per-worker `BatchSink`
  that resolves bucket controls, groups deltas by counter object, splits chunks, and runs the
  read -> ghost check -> prepare -> compare-and-swap -> schedule state machine.
- `Manager` (`ingress/include/tiering/ingress/pipeline.h`): exclusive process lock, Unix datagram
  receiver, per-worker counter and flush threads, and bounded shutdown drain.
- `rgw-tiering-ingress` (`ingress/cmd/rgw-tiering-ingress/main.cc`): service binary linking
  public `librados` through `tiering_rados`.

## Build

The core library and unit tests build without `librados`. When `librados` C++ development headers
and libraries are installed, CMake also builds `rgw-tiering-ingress`.

```sh
cmake --preset release && cmake --build --preset release --target rgw-tiering-ingress
```

## Run

```sh
rgw-tiering-ingress --config /etc/rgw-tiering/ingress.json
```

The configuration file is strict JSON; unknown fields and type mismatches are rejected.
The service acquires `lock_path` before connecting to RADOS, reads `day_seconds` once from
`tiering.mode`, prints metrics summaries every 10 seconds to `stderr`, and handles `SIGINT` and
`SIGTERM` for graceful drain.

## Exit codes

- `0`: clean shutdown after draining all queued work.
- `1`: fatal startup or configuration error, or workers still active when shutdown grace expires.
- `2`: corrupt `tiering.mode` record at startup, or incomplete drain on shutdown.

## Tests

Unit tests run via CTest (`ingress_*_test`). Cluster tests live in `tests/test_ingress.py` and run
with `pytest` against a live Ceph cluster on dedicated temporary pools.
