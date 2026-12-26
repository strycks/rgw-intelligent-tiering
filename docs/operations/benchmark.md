# Benchmark Operations Runbook

This guide covers building the C++ component images and Lua sender module, deploying them with
Docker Compose, running benchmark phases, and working with evidence using `rgw-tiering-bench`.

For package installation and unit tests, see [bench/README.md](../../bench/README.md).
For Ceph `21.2.2` metric and probe differences from the Go version, see
[ADR 0008](../adr/0008-bench-ceph-v21.md).

## 1. Path and socket conventions

| Item | Path |
|---|---|
| Ingress socket directory (host and containers) | `/run/rgw-tiering-ingress` (`0755`, owner `10001:10001`) |
| Access datagram socket | `/run/rgw-tiering-ingress/access.sock` |
| Transition socket directory (host and containers) | `/run/rgw-tiering-transition` (`0755`, owner `10001:10001`) |
| Transition RPC socket | `/run/rgw-tiering-transition/transition.sock` |
| Sender module in RGW container | `/opt/rgw-tiering/sender/rgw_tiering_sender.so` |

`compose/config/ingress.json` (`socket_path`), `sender/postrequest.lua` (when patched by
`build-sender.sh`), and the build default in `container_build.py` all use
`/run/rgw-tiering-ingress/access.sock`.

Create host socket directories and adjust keyring permissions so UID/GID `10001:10001` can use
them:

```sh
install -d -o 10001 -g 10001 -m 0755 /run/rgw-tiering-ingress
install -d -o 10001 -g 10001 -m 0755 /run/rgw-tiering-transition
chown root:10001 /etc/ceph/ceph.client.rgw-tier*.keyring
chmod 0640 /etc/ceph/ceph.client.rgw-tier*.keyring
```

Example cephadm RGW mounts:

```yaml
extra_container_args:
  - "-v"
  - "/run/rgw-tiering-ingress:/run/rgw-tiering-ingress"
  - "-v"
  - "/opt/rgw-tiering/sender:/opt/rgw-tiering/sender:ro"
```

## 2. Building images and the sender module

The three C++ service images run on `ubuntu:24.04` (matching the Ceph v21.2.2 build environment and
`librados.so.2`). The sender module is built separately inside `quay.io/ceph/ceph:v21.2.2`
(Rocky Linux 10, Lua 5.4, glibc 2.39) so it matches the runtime loaded by RGW.

All build logic lives in `bench/rgw_tiering_bench/container_build.py`; the scripts in
`bench/container/` are thin wrappers.

### Remote build

`--host` and `--baseline` are required. `--remote-root` must resolve under `/scratch/bench-images`,
`/scratch/bench`, or `/scratch/bench-lifecycle`.

```sh
bench/container/build-on-vm.sh \
  --host <build-host> \
  --baseline <commit> \
  --remote-root /scratch/bench-images \
  --tag cpp-<short-sha> \
  --build-image tiering-unit:local \
  --cpuset-cpus 10-15 \
  --build-jobs 6 \
  --prebuilt-transitiond
```

Pass `--prebuilt-transitiond` to package the existing `rgw-tier-transitiond` binary in
the Ceph build tree (omit it to run `ninja rgw-tier-transitiond`). When running directly with
`bench/container/build-images.sh`, use `--ceph-build <dir>`, `--ceph-source <dir>`, and
`--skip-sender` as needed (`build-on-vm.sh` does not accept those three flags). Builds refuse any
transitiond binary containing `RGW_TIER_TRANSITIOND_TEST_HOOKS_BUILD`, refuse ambiguous
`rgw-tier-transitiond` candidates, verify `CMakeCache.txt` points at the synced `transitiond`
source when invoking Ninja, and refuse to overwrite a non-empty output directory.

### Output layout

Under `<remote-root>/out/<tag>/`:

- `images/rgw-tiering-agent-<tag>.tar.gz`, `rgw-tiering-ingress-<tag>.tar.gz`,
  `rgw-tiering-transitiond-<tag>.tar.gz`
- `images/<component>.ldd.txt` (verified to contain no `not found`)
- `sender/rgw_tiering_sender.so`, `sender/postrequest.lua`, `sender/build-env.txt`,
  `sender/strip.json` (omitted when `--skip-sender` is used)
- `SHA256SUMS` covering `images/` and (when built) `sender/`
- `provenance.json` written atomically at the end, recording revision, tag, baseline,
  `python_version`, `docker_version`, `ceph_build_path`, `build_image`, `sender_image`,
  before/after strip sizes and SHA-256 hashes, image IDs/sizes, archive hashes, and sender strip
  metadata (or `sender: null` with `sender_skipped: true`)

### Sender-only build

```sh
bench/container/build-sender.sh \
  --src <repo-root> \
  --out <empty-out-dir> \
  --rgw-module-path /opt/rgw-tiering/sender/rgw_tiering_sender.so \
  --rgw-socket-path /run/rgw-tiering-ingress/access.sock
```

The script compiles `sender/rgw_tiering_sender.c` and `sender/access_wire.c` inside
`quay.io/ceph/ceph:v21.2.2`, strips the module, verifies `luaopen_rgw_tiering_sender` loads with
that image's Lua interpreter, and writes `rgw_tiering_sender.so`, `postrequest.lua`,
`build-env.txt`, and `strip.json` directly into `<empty-out-dir>` (whereas full `build-images.sh`
places them under `<out-dir>/sender/`).

## 3. CephX identities and Compose deployment

Create three service identities with restricted pool capabilities in production (lab clusters may
use broader `osd 'allow rwx'` during testing):

- `client.rgw-tiering-agent`
- `client.rgw-tier-transition`
- `client.rgw-tiering-ingress`

Load the matching image archives on each host (`docker load -i images/<archive>.tar.gz`). Copy
`bench/compose/` to the host, copy `env.example` to `.env`, and set `TAG`, `CEPH_CONF`, keyring
paths, and (on each RGW host) a distinct decimal `INGRESS_ID_FILE` (`1`, `2`, `3`).

Keep `policy.tiers` in `compose/config/agent.json` equal to `allowed_storage_classes` in
`compose/config/transitiond.json`, and keep `transitiond.worker_threads >= agent.worker_count`.

Copy the built sender module into the RGW host mount and install the patched Lua script. Use
`<out-dir>/sender/` after `build-images.sh`, or `<empty-out-dir>/` directly after standalone
`build-sender.sh` (do not use the unpatched `sender/postrequest.lua` in the repository root):

```sh
# Using output from build-images.sh (<out-dir>/sender/).
# For standalone build-sender.sh, omit "/sender" from the source paths below.
install -d -m 0755 /opt/rgw-tiering/sender
install -m 0755 <out-dir>/sender/rgw_tiering_sender.so /opt/rgw-tiering/sender/rgw_tiering_sender.so
radosgw-admin script put --context=postrequest --infile=<out-dir>/sender/postrequest.lua
```

To configure the shared logical day length cleanly across services:

```sh
# 1. Stop services first
docker compose --profile agent down
docker compose --profile ingress down

# 2. Set day_seconds once on the agent host
docker compose --profile agent run --rm --no-deps agent \
  mode set --config /etc/rgw-tiering/agent.json --day-seconds 60

# 3. Start services
docker compose --profile agent up -d
docker compose --profile ingress up -d
```

For single-host `vstart` testing, always pass **both** `-f compose.yaml -f compose.vstart.yaml`
so base service images and mounts are preserved while enabling `network_mode: host`:

```sh
docker compose --env-file .env -f compose.yaml -f compose.vstart.yaml config --quiet
docker compose --env-file .env -f compose.yaml -f compose.vstart.yaml --profile agent up -d
docker compose --env-file .env -f compose.yaml -f compose.vstart.yaml --profile ingress up -d
```

Validate any edited Compose configuration before starting services:

```sh
docker compose --env-file .env -f compose.yaml config --quiet
```

All services configure `json-file` logging with `max-size: "256m"` and `max-file: "4"`.

## 4. Running a benchmark and handling evidence

Export S3 credentials in the environment before running `preflight`, `warp`, or `wait`:

```sh
export AWS_ACCESS_KEY_ID=<key>
export AWS_SECRET_ACCESS_KEY=<secret>
```

Credentials are passed to `warp` solely through `WARP_ACCESS_KEY` and `WARP_SECRET_KEY` and are
redacted from command transcripts.

### Pipeline

```sh
RUN_ID=$(rgw-tiering-bench preflight --config bench.json)
rgw-tiering-bench warp put --config bench.json --run "$RUN_ID"
rgw-tiering-bench wait --config bench.json --run "$RUN_ID" --phase settle
rgw-tiering-bench warp get --config bench.json --run "$RUN_ID"
rgw-tiering-bench wait --config bench.json --run "$RUN_ID" --phase resettle
rgw-tiering-bench collect --config bench.json --run "$RUN_ID"
rgw-tiering-bench pack --config bench.json --run "$RUN_ID"
```

- `preflight`: verifies Ceph `21.2.2`, snapshots cluster status, checks host clock offsets,
  inspects containers (running, zero restarts, bounded `json-file` logs, max age) and provenance
  image IDs, confirms all agent hosts agree on `day_seconds` and form a unique shard permutation
  (`0..N-1`), secret-scans fetched container configs, validates bucket placement/emptiness/lifecycle,
  checks `warp --version`, and records Prometheus metric availability.
- `warp put`: runs the warp prepare phase (`--objects`, `--noclear`, `--full`), runs
  `warp analyze --json` (recording a manifest warning on failure instead of aborting), lists all
  objects via `boto3` into `warp/put/listing.json`, checks count equals `object_count`, and stores
  `n_observed` in `manifest.json`.
- `wait`: polls bucket distribution on a fixed `list_interval_s` tick after the first sample and
  appends samples to `wait/<phase>/listing.jsonl`. Exit codes: `0` (`SETTLED`), `1`
  (runtime/count mismatch/interrupt), `3` (`STALLED`, `TIMEOUT`, or `NO_PROMOTION`). Note:
  `SETTLED` is a sampled count (as in Go), not proof of quiescence between paginated listings.
- `warp get`: runs `warp get --list-existing --full` and `warp analyze --json`. Rejected with exit
  `2` when `system` is `lifecycle`.
- `wait --phase resettle`: requires observing a drop below `n_observed` before `SETTLED`; reports
  `NO_PROMOTION` if all listings stay at target for `stall_window_s`. Rejected with exit `2` when
  `system` is `lifecycle`.
- `collect`: gathers container `inspect` and `docker logs --timestamps` (verifying the agent
  `startup` event is still present at the head) or the five RGW lifecycle/Ceph status commands in
  `lifecycle` mode, queries Prometheus over `[put_start - 5m, last_end + 5m]`, writes
  `grafana/links.txt`, and publishes `post/collect_errors.json` atomically. Repeating `collect`
  replaces earlier outputs in place (even on failure, recording errors in
  `post/collect_errors.json`) and leaves `collect.incomplete` behind if interrupted, so copy the
  run directory before repeating it.

### `mark`

Append a manual timestamped marker to `phases.jsonl` inside `<evidence_root>/<RUN_ID>`:

```sh
rgw-tiering-bench mark --config bench.json --run <RUN_ID> --name "restarted ingress"
```

### `pack`

Scan an evidence directory for credentials (CephX keys, AWS keys, private keys; refuses to archive
if any file cannot be scanned) and write `<RUN_ID>.tar.gz` atomically alongside its checksum entry.
Warp raw benchdata files (`warp/put/warp-put.csv.zst`, `warp/get/warp-get.csv.zst`) are exempted.

```sh
rgw-tiering-bench pack --evidence <evidence-dir>
# or
rgw-tiering-bench pack --config bench.json --run <RUN_ID>
```

### `export`

Read an evidence directory and atomically swap `<out>` (default `<evidence-dir>/graphs`) with:

- `phases.csv`, `listing.csv`, `unparsable.csv`, `SCHEMA.md`
- `prom/_status.csv` and `prom/<query_id>.csv` (queries read directly by name from the registry;
  `SKIPPED` queries omitted)
- `components/<component>__<host>__<event>.csv` (created only when parsed log records exist)
- `settle_summary.csv` (transition bounds relative to the last `OK` `put` `end` event)

```sh
rgw-tiering-bench export --evidence <evidence-dir> [--out <graphs-dir>]
```

Required metadata: `config/bench.json` (`storage_classes`, `target_storage_class`,
`list_interval_s`), `manifest.json` (`run_id`, `n_observed`; `system` defaults to `"unknown"`),
`phases.jsonl`, and `logs/`. If removing the old backup directory fails after the new output is
published, `export` prints a warning naming the leftover `.old-<pid>` directory and exits `0`.

### `compare`

Validate and compare two exported evidence directories across `object_count`, `object_size`,
`storage_classes`, `target_storage_class`, `list_interval_s`, and `day_seconds`, then atomically
publish `compare.csv` and `compare.json`:

```sh
rgw-tiering-bench compare \
  --evidence <run-a-dir> \
  --evidence <run-b-dir> \
  --out <out-dir>
```

`--out` must not exist or must be an empty directory. Exit codes:

- `0`: parity check passed and `compare.csv` / `compare.json` published.
- `1`: read/parse error, invalid or missing metadata, field mismatch, or publish failure.
- `2`: wrong argument count, empty/non-empty/invalid `--out`, or missing
  `graphs/settle_summary.csv`.
