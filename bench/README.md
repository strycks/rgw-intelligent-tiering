# Benchmark Tool (`rgw-tiering-bench`)

Python package for running, packaging, scanning, exporting, and comparing RGW intelligent tiering
benchmark evidence, plus container build tooling and Docker Compose configs for the C++ services.

See [docs/operations/benchmark.md](../docs/operations/benchmark.md) for the operator runbook,
container paths, CephX setup, and compose deployment details.

## Install and test

Requires Python 3.12 or newer (container build helpers also run on Python 3.10 for Ubuntu 22.04
build hosts).

```sh
cd bench
python3 -m venv .venv
.venv/bin/pip install -e ".[dev]"
.venv/bin/ruff format --check .
.venv/bin/ruff check .
.venv/bin/mypy --strict
.venv/bin/pytest
```

## Available commands

```sh
rgw-tiering-bench preflight --config bench.json
rgw-tiering-bench warp put --config bench.json --run <RUN_ID>
rgw-tiering-bench wait --config bench.json --run <RUN_ID> --phase settle
rgw-tiering-bench warp get --config bench.json --run <RUN_ID>
rgw-tiering-bench wait --config bench.json --run <RUN_ID> --phase resettle
rgw-tiering-bench collect --config bench.json --run <RUN_ID>
rgw-tiering-bench pack --config bench.json --run <RUN_ID>
rgw-tiering-bench export --evidence <dir> [--out <dir>]
rgw-tiering-bench compare --evidence <dirA> --evidence <dirB> --out <dir>
rgw-tiering-bench mark --config bench.json --run <RUN_ID> --name <text>
```

## Layout

- `rgw_tiering_bench/` — Python package (`config`, `strict_json`, `strict_readers`, `phases`,
  `runner`, `logparse`, `secret`, `pack`, `export`, `compare`, `warp`, `wait`, `prom`,
  `preflight`, `collect`, `format_util`, `container_build`, `sender_config`, `cli`).
- `container/` — `ubuntu:24.04` Dockerfiles for `agent`, `ingress`, and `transitiond`, plus thin
  wrappers (`build-images.sh`, `build-sender.sh`, `build-on-vm.sh`).
- `compose/` — `compose.yaml`, `compose.vstart.yaml`, `env.example`, and sample configs.
- `tests/` — unit tests and golden fixtures.
