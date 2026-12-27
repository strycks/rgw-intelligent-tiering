# RGW Intelligent Tiering

> **Early development.** This is a C++ rewrite, made in December 2026 for Ceph v21.2.2, of the
> [original Go prototype](https://github.com/strycks/rgw-intelligent-tiering-go) from
> August–October 2026 (for Ceph v18.2.5). It is not production-ready.

RGW Intelligent Tiering automatically moves Ceph Object Gateway (RGW) objects between storage
classes based on an access score counted from eligible GET, PUT, destination CopyObject, and
CompleteMultipartUpload requests. It is for Ceph operators who want access-driven tiering without
modifying Ceph itself, keeping all tiering state in dedicated RADOS pools and moving data only
through RGW's own transition path.

## How it works

```mermaid
flowchart LR
    client[S3 client] --> rgw["RGW + sender<br/>(Lua + C module)"]
    rgw -- "Unix datagram" --> ingress["ingress"]
    ingress -- "counters, schedule" --> omap[("RADOS OMAP<br/>dedicated pools")]
    agent["agent"] <-- "read, CAS" --> omap
    agent -- "Unix stream" --> td["transitiond"]
    td -- "RGW SAL" --> data[("RGW data pools")]
    algo["algo (offline)<br/>simulator"] -. "shared core<br/>policy" .-> agent
```

All components except `transitiond` avoid RGW internal headers. `core` and `algo` have no Ceph
dependency and compile with `-ffp-contract=off` (see [ADR 0010](docs/adr/0010-native-math-and-random.md)).

## Requirements

- **Basic suite (no Ceph):** GCC 13, CMake >= 3.28, Ninja, Python 3, `nlohmann_json` >= 3.10,
  zlib and OpenSSL development files, and GoogleTest/GoogleMock.
- **Optional targets:** `librados` C++ development files (`agent`, `ingress`, and live
  `rados_store_test` cases) and Lua 5.4 development files (`sender`, which uses host Lua symbols,
  not Ceph linkage). `transitiond` builds against a Ceph source/build tree via
  [`tools/ceph/build-transitiond.sh`](tools/ceph/build-transitiond.sh).
- **Ceph version:** `transitiond` checks its linked Ceph version at startup and requires v21.2.1
  or later, matching the cluster's RGW release (developed and tested against v21.2.2; benchmark
  preflight separately requires 21.2.2). Earlier versions can report success after losing the final
  ID-tag fence. Ceph v20.2.1 and v21.x through v21.2.2 also skip the final ID-tag check for objects
  with a version ID; see [known limits](docs/design/transitiond.md#known-limits).

## Build and test

Build and run the unit test suite (including `Docs.ConfigurationKeysMatchParsers`):

```sh
cmake --preset debug
cmake --build --preset debug
ctest --preset debug
```

Other presets in [`CMakePresets.json`](CMakePresets.json) are `release`, `asan`, and `tsan`.
Cluster tests live under `tests/` (`pytest`) and require a disposable vstart cluster. Building the
deployable binaries is covered in [deployment.md](docs/operations/deployment.md#step-0-build-and-install-the-binaries).

## Try it

**Without Ceph (offline simulator):** from a fresh clone, build `rgw-tiering-sim` and run one
example trace generation and full pipeline:

```sh
cmake --preset release
cmake --build --preset release --target rgw-tiering-sim
./build-release/algo/rgw-tiering-sim gen --config algo/examples/synthetic/tiny.json --out-dir /tmp/it-trace
./build-release/algo/rgw-tiering-sim run --experiment algo/examples/experiment.mixed.json --out-dir /tmp/it-run
```

Expected output (with your run ID) writes `trace.csv.gz`/`trace.meta.json` to `/tmp/it-trace` and
`categories/`, `logs/`, `trace/`, `manifest.json`, `payback.json`, `report.md`, and
`trace_summary.json` to `/tmp/it-run`:

```text
gen: created 50 objects across 20 days
run: complete, run_id=<UTC timestamp> out_dir=/tmp/it-run categories=7
```

**On a throwaway cluster:** `tools/ceph/vstart.sh` expects a packaged Ceph v21.2.2 runtime under
`/ceph`, which does not include the Ceph source or build tree; build `transitiond` on the build
host before packaging (or deploy it with `tools/ceph/deploy-transitiond.sh`). Then configure the
shell environment, pools, placement target, CephX users, minimal configs, and sender script per
[deployment.md](docs/operations/deployment.md) and its
[vstart notes](docs/operations/deployment.md#6-throwaway-vstart-cluster), and stop the tiering
processes before running `tools/ceph/vstart.sh stop`.

## Documentation

| Topic | Documents |
|---|---|
| Design | [architecture](docs/design/architecture.md), [transitiond](docs/design/transitiond.md), [agent](docs/design/agent.md), [ingress](docs/design/ingress.md), [sender](docs/design/sender.md), [scoring](docs/design/scoring.md), [simulator](docs/design/simulator.md) |
| Reference | [wire & OMAP protocol](docs/protocol.md), [configuration keys](docs/configuration.md) |
| Operations | [deployment & lifecycle](docs/operations/deployment.md), [runbook](docs/operations/runbook.md), [benchmark](docs/operations/benchmark.md) |
| Simulator benchmark | [C++ vs Go simulator](docs/design/simulator-benchmark.md) |
| Decisions (ADRs) | [0001](docs/adr/0001-codec-differences-from-go.md), [0002](docs/adr/0002-strict-json-configuration.md), [0003](docs/adr/0003-trace-gzip-compression.md), [0004](docs/adr/0004-ingress-differences-from-go.md), [0005](docs/adr/0005-agent-differences.md), [0006](docs/adr/0006-sender-socket-path.md), [0007](docs/adr/0007-simulator-manifest-v4.md), [0008](docs/adr/0008-bench-ceph-v21.md), [0009](docs/adr/0009-ingress-handoff-limits.md), [0010](docs/adr/0010-native-math-and-random.md) |
| Components | [sender](sender/README.md), [ingress](ingress/README.md), [agent](agent/README.md), [transitiond](transitiond/README.md), [algo](algo/README.md), [bench](bench/README.md) |

## Status and limits

- Not affiliated with or endorsed by the Ceph project.
- Access capture fails open and has no durable buffering: events missed while ingress is down or
  overloaded are dropped without affecting S3 requests (see [ingress](docs/design/ingress.md#known-limits)).
- On affected Ceph releases (v20.2.1 and v21.x through v21.2.2), objects with a version ID hit the
  upstream fencing defect linked above.
- No benchmark numbers are claimed in this README; see [benchmark.md](docs/operations/benchmark.md)
  for measurement procedures and [simulator-benchmark.md](docs/design/simulator-benchmark.md) for
  offline simulator results.

## License

Licensed under LGPL-2.1-or-later; see [LICENSE](LICENSE). Third-party code notices and licenses
are listed in [NOTICE](NOTICE).
