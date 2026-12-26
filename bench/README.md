# Benchmark Tool (`rgw-tiering-bench`)

Python package for packaging, scanning, exporting, and comparing RGW intelligent tiering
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
rgw-tiering-bench export --evidence <dir> [--out <dir>]
rgw-tiering-bench compare --evidence <dirA> --evidence <dirB> --out <dir>
rgw-tiering-bench mark --config bench.json --run <RUN_ID> --name <text>
rgw-tiering-bench pack --evidence <dir>
rgw-tiering-bench pack --config bench.json --run <RUN_ID>
```

`preflight`, `warp put`, `warp get`, `wait`, and `collect` appear in usage output but are not yet
registered in this repository.

## Layout

- `rgw_tiering_bench/` — Python package (`config`, `strict_json`, `phases`, `runner`, `logparse`,
  `secret`, `pack`, `export`, `compare`, `format_util`, `container_build`, `sender_config`, `cli`).
- `container/` — `ubuntu:24.04` Dockerfiles for `agent`, `ingress`, and `transitiond`, plus thin
  wrappers (`build-images.sh`, `build-sender.sh`, `build-on-vm.sh`).
- `compose/` — `compose.yaml`, `compose.vstart.yaml`, `env.example`, and sample configs.
- `tests/` — unit tests and golden fixtures.
