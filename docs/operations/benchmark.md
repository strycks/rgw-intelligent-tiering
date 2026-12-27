# Benchmark Operations Runbook

This guide covers building the C++ component images and Lua sender module, deploying them with
Docker Compose, running benchmark phases, and working with evidence using `rgw-tiering-bench`.

For package installation and unit tests, see [bench/README.md](../../bench/README.md).
For Ceph `21.2.2` metric and probe differences from the Go version, see
[ADR 0008](../adr/0008-bench-ceph-v21.md).

## 0. Prerequisites

This runbook targets a dedicated cluster without other `postrequest` Lua scripts and without
production tiering data; `mode set` with the same `day_seconds` keeps the current namespace, while
a different `day_seconds` selects that day length's namespace, which may already hold data (follow
[deployment.md](deployment.md#4-mode-switch-day_seconds) before changing day length on an existing
deployment).
The reference benchmark compares runs using `day_seconds` `60`, `object_count` `10000`,
`object_size` `4KiB`, and `list_interval_s` `10`, with the same values for both runs and a new empty
bucket each (production uses `day_seconds` `86400`, which would make a benchmark run take days).
The smaller values in [bench.example.json](../../bench/compose/bench.example.json)
(`object_count` `200`, `get_duration` `30s`, `list_interval_s` `5`) are for a quick trial; when
scaling to `10000` objects, increase `settle_timeout_s`, `stall_window_s`, and `resettle_timeout_s`
so `wait` does not exit `TIMEOUT` or `STALLED` (exit `3`) before the larger batch finishes or
between slower tier transitions (`warp` timeouts are derived automatically from the configured
duration plus `300s`).
See [deployment.md](deployment.md) for the cluster setup that this runbook builds on. Confirm the
following exist on the target hosts before starting services or running `preflight`:

- **Pools and placement**: `default.rgw.buckets.cold` (with application `rgw`), `tiering-state`,
  `tiering-control`, `tiering-cnt`, and `tiering-schedule` (with application `rados`, matching
  [deployment.md](deployment.md#step-1-create-tiering-pools-and-cold-storage-pool)), and the
  `intelligent-tiering` placement rule. Missing `default.rgw.buckets.cold` causes `transitiond` to
  fail every transition with `open_pool_ctx() returned -1` (`INTERNAL_ERROR`).
- **Host directories and ingress ID**: on a fresh host, create `/etc/ceph` before installing
  keyrings (`install -d -m 0755 /etc/ceph /etc/rgw-tiering /opt/rgw-tiering/sender`), and write a
  distinct decimal ingress ID into `/etc/rgw-tiering/ingress-id` (`chmod 0644`).
- **Prometheus and exporters**: enable `ceph mgr module enable prometheus` and run a Prometheus
  server (for example `prom/prometheus:v3.5.0 --network host`).
  - `mgr/prometheus` alone populates (`OK`): `pool_objects`, `pool_stored`, `pool_rd_ops`,
    `pool_wr_ops`, `pool_rd_bytes`, `pool_wr_bytes`, `osd_commit_lat`, and `health`.
  - Without `node_exporter`, these queries return `EMPTY`: `node_cpu`, `node_mem_avail`,
    `node_disk_util`, `node_disk_read_bytes`, `node_disk_write_bytes`, `node_disk_read_iops`,
    `node_disk_write_iops`, `node_net_rx_bytes`, and `node_net_tx_bytes`.
  - Without `ceph-exporter`, these queries return `EMPTY`: `rgw_req`, `rgw_get_lat`, `rgw_put_lat`,
    `osd_r_lat`, and `osd_w_lat`.
- **Warp `v1.6.1`**: the GitHub `v1.6.1` release publishes `warp-rdma_linux_amd64.tar.gz`
  (SHA-256 `f5b5f565197759285655254b897b8e0a79134b55bd1cd25c80fec6a3c2e723b3`). The binary has
  RPATH `$ORIGIN/lib` and bundles `libcuobjclient.so.1` and `libcufile.so.0` under
  `warp-rdma/lib/`. Keep `lib/` alongside `warp` (for example, unpack to `/opt/warp-rdma`
  and symlink `ln -sf /opt/warp-rdma/warp /usr/local/bin/warp`). Expected `warp --version` output:
  `warp version v1.6.1 - bd3cedbacba8`.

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

Create host socket directories so UID/GID `10001:10001` can use them:

```sh
install -d -o 10001 -g 10001 -m 0755 /run/rgw-tiering-ingress
install -d -o 10001 -g 10001 -m 0755 /run/rgw-tiering-transition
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
`/scratch/bench`, or `/scratch/bench-lifecycle`. `build-on-vm.sh` requires a clean Git checkout
with `--baseline` (not a `git archive` tree); to build from an archived revision, run
`bench/container/build-images.sh` directly under an allowed root.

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
- `SHA256SUMS` covering `images/` (excluding `images/*.ldd.txt`) and (when built) `sender/`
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

Create the three service identities using the Compose client names below and the tested `mon` and
`osd` capabilities (`tier_caps` and `transition_caps`) from
[deployment.md](deployment.md#1-ceph-users-and-capabilities) — no wildcard `osd "allow rwx"` and no
`mgr` grant. (The Compose files use `client.rgw-tiering-agent` and `client.rgw-tiering-ingress`,
whereas `deployment.md` uses `client.rgw-tier-agent` and `client.rgw-tier-ingress`.) Run with
`umask 077` in a private temporary directory and write keys with `-o`:

- `client.rgw-tiering-agent` (`$agent_caps`)
- `client.rgw-tier-transition` (`$transition_caps`)
- `client.rgw-tiering-ingress` (`$ingress_caps`)

```bash
(
  set -euo pipefail
  umask 077
  keydir=$(mktemp -d)
  trap 'rm -rf "$keydir"' EXIT

  install -d -m 0755 /etc/ceph /etc/rgw-tiering /opt/rgw-tiering/sender
  printf "1\n" > /etc/rgw-tiering/ingress-id
  chmod 0644 /etc/rgw-tiering/ingress-id

  # Paste tier_caps() and transition_caps from deployment.md#1-ceph-users-and-capabilities here.
  tier_caps 60
  ceph auth get-or-create client.rgw-tiering-agent mon 'allow r' osd "$agent_caps" -o "$keydir/agent.keyring"
  ceph auth get-or-create client.rgw-tier-transition mon 'allow r' osd "$transition_caps" -o "$keydir/transition.keyring"
  ceph auth get-or-create client.rgw-tiering-ingress mon 'allow r' osd "$ingress_caps" -o "$keydir/ingress.keyring"

  install -o root -g 10001 -m 0640 "$keydir/agent.keyring" /etc/ceph/ceph.client.rgw-tiering-agent.keyring
  install -o root -g 10001 -m 0640 "$keydir/transition.keyring" /etc/ceph/ceph.client.rgw-tier-transition.keyring
  install -o root -g 10001 -m 0640 "$keydir/ingress.keyring" /etc/ceph/ceph.client.rgw-tiering-ingress.keyring
)
```

The benchmark CLI itself (`rgw-tiering-bench`) runs administrative `ceph` and `radosgw-admin`
commands through `ceph_cmd`; setting `day_seconds` via `mode set` also requires an administrator
identity (see [deployment.md](deployment.md#step-4-initialize-mode-as-administrator)) because
`$agent_caps` grants only read access to `tiering.mode`.

Load the matching image archives on each host (`docker load -i images/<archive>.tar.gz`). Copy
`bench/compose/` to the host, copy `env.example` to `.env`, and set `TAG`, `CEPH_CONF`, keyring
paths, and (on each RGW host) a distinct decimal `INGRESS_ID_FILE` (`1`, `2`, `3`).

The default configs in `bench/compose/config/*.json` include only `STANDARD` and `COLD` (matching
[deployment.md](deployment.md)). Keep `policy.tiers` in `compose/config/agent.json` equal to
`allowed_storage_classes` in `compose/config/transitiond.json`, and keep
`transitiond.worker_threads >= agent.worker_count`. `rgw-tiering-ingress` writes `INGRESS_METRICS:`
lines to stdout (matching Go) and startup and error diagnostics to stderr.

After each phase check `dropped_delta_handoff` in `INGRESS_METRICS:`: it must be `0`, or the run
undercounts accesses. With the default handoff limits this happens when flushes fall behind for more
than about 1.5 seconds, as on hard disks; see
[lost counts on slow storage](runbook.md#lost-counts-on-slow-storage).

Copy the built sender module into the RGW host mount and install the patched Lua script. Set
`sender_dir` to `<out-dir>/sender` after `build-images.sh`, or `<empty-out-dir>` directly after
standalone `build-sender.sh` (do not use the unpatched `sender/postrequest.lua` in the repository
root). The block checks `script get` first and stops without installing anything if another script
is present:

```bash
(
  set -euo pipefail
  sender_dir="<out-dir>/sender"
  test -f "$sender_dir/rgw_tiering_sender.so"
  test -f "$sender_dir/postrequest.lua"

  tmp_cur="$(mktemp)"
  trap 'rm -f "$tmp_cur"' EXIT
  radosgw-admin script get --context=postrequest > "$tmp_cur"
  current="$(cat -- "$tmp_cur" && printf x)"
  current="${current%x}"
  current="${current%$'\n'}"
  expected="$(cat -- "$sender_dir/postrequest.lua" && printf x)"
  expected="${expected%x}"
  if [ "$current" != "no script exists for context: postrequest" ] && [ "$current" != "$expected" ]; then
    printf 'unexpected postrequest script already installed\n' >&2
    exit 1
  fi

  install -d -m 0755 /opt/rgw-tiering/sender
  install -m 0755 "$sender_dir/rgw_tiering_sender.so" /opt/rgw-tiering/sender/rgw_tiering_sender.so
  radosgw-admin script put --context=postrequest --infile="$sender_dir/postrequest.lua"
)
```

Only if the previous block ended with `0`, configure the shared logical day length and restart
services using only the `agent` image (with the admin config from
[deployment.md](deployment.md#step-4-initialize-mode-as-administrator) and the admin keyring
mounted read-only). Run this block as `root` or as an account that can read
`/opt/rgw-tiering/admin.json` and `/etc/ceph/ceph.client.admin.keyring`:

```bash
(
  set -euo pipefail
  docker compose --env-file .env -f compose.yaml --profile agent down
  docker compose --env-file .env -f compose.yaml --profile ingress down
  docker compose --env-file .env -f compose.yaml --profile agent run --rm --no-deps \
    --user "$(id -u):$(id -g)" \
    -v /opt/rgw-tiering/admin.json:/etc/rgw-tiering/admin.json:ro \
    -v /etc/ceph/ceph.client.admin.keyring:/etc/ceph/ceph.client.admin.keyring:ro \
    agent mode set --config /etc/rgw-tiering/admin.json --day-seconds 60
  docker compose --env-file .env -f compose.yaml --profile agent up -d
  docker compose --env-file .env -f compose.yaml --profile ingress up -d
)
```

Restart the services before each run because `preflight` rejects containers older than
`max_container_age_s`.

For single-host `vstart` testing, always pass **both** `-f compose.yaml -f compose.vstart.yaml`
so base service images and mounts are preserved while enabling `network_mode: host` (same account
requirements as above):

```bash
(
  set -euo pipefail
  docker compose --env-file .env -f compose.yaml -f compose.vstart.yaml config --quiet
  docker compose --env-file .env -f compose.yaml -f compose.vstart.yaml --profile agent down
  docker compose --env-file .env -f compose.yaml -f compose.vstart.yaml --profile ingress down
  docker compose --env-file .env -f compose.yaml -f compose.vstart.yaml --profile agent run --rm --no-deps \
    --user "$(id -u):$(id -g)" \
    -v /opt/rgw-tiering/admin.json:/etc/rgw-tiering/admin.json:ro \
    -v /etc/ceph/ceph.client.admin.keyring:/etc/ceph/ceph.client.admin.keyring:ro \
    agent mode set --config /etc/rgw-tiering/admin.json --day-seconds 60
  docker compose --env-file .env -f compose.yaml -f compose.vstart.yaml --profile agent up -d
  docker compose --env-file .env -f compose.yaml -f compose.vstart.yaml --profile ingress up -d
)
```

Start Prometheus on the host network (for example, mounting a `prometheus.yml` that scrapes
`mgr/prometheus` and, when installed, `node_exporter` and `ceph-exporter`):

```sh
docker run -d --name bench-prom --network host \
  -v /path/to/prometheus.yml:/etc/prometheus/prometheus.yml:ro \
  prom/prometheus:v3.5.0 --config.file=/etc/prometheus/prometheus.yml --web.listen-address=127.0.0.1:9090
```

Validate any edited Compose configuration before starting services:

```sh
docker compose --env-file .env -f compose.yaml config --quiet
```

All services configure `json-file` logging with `max-size: "256m"` and `max-file: "4"`.

## 4. Running a benchmark and handling evidence

A validated example configuration lives at
[bench/compose/bench.example.json](../../bench/compose/bench.example.json). Check these fields
before running:

- `ceph_cmd`: `[]` runs `ceph` and `radosgw-admin` directly from `PATH`. When they are not on
  `PATH`, set a command prefix (for example `["/usr/local/bin/ceph-prefix"]` dispatching `$1` to
  `ceph` or `radosgw-admin`), not `["ceph"]`.
- `hosts[].address`: values `"local"`, `"127.0.0.1"`, and `"localhost"` run locally without SSH.
- `provenance_file`: copy `provenance.json` from the build output directory
  (`<remote-root>/out/<tag>/provenance.json`, see section 2) to this path on the runner host; it is
  required for both `agent` and `lifecycle` runs.
- `grafana_url`: omitted in `bench.example.json` (in which case `collect` removes any prior
  `grafana/links.txt` and writes none). Set `grafana_url` to generate `grafana/links.txt` and
  capture dashboard screenshots before `pack`.

Create a dedicated benchmark user whose generated credentials are stored in a private file reused by
both runs (`/root/bench-credentials.json`, never in command arguments or on the terminal). If the
file already exists, it is reused without recreating the user; if the user exists without the file,
the block stops:

```bash
(
  set -euo pipefail
  umask 077
  cred_file="/root/bench-credentials.json"
  if [ -e "$cred_file" ]; then
    test -s "$cred_file"
  else
    users="$(radosgw-admin metadata list user)"
    if ! python3 -c 'import json, sys; sys.exit("bench" in json.loads(sys.argv[1]))' "$users"; then
      printf 'user bench exists without %s, or the user list is unreadable\n' "$cred_file" >&2
      exit 1
    fi
    tmp_file="$(mktemp "$(dirname "$cred_file")/.bench-credentials.XXXXXX")"
    trap 'rm -f "$tmp_file"' EXIT
    radosgw-admin user create --uid=bench --display-name="Bench" > "$tmp_file"
    test -s "$tmp_file"
    mv -f "$tmp_file" "$cred_file"
  fi
  radosgw-admin user modify --uid=bench --placement-id=intelligent-tiering > /dev/null
)
```

Only if the previous block ended with `0`, export both credentials from `/root/bench-credentials.json`
(nothing is exported if either read fails or yields an empty value):

```bash
bench_key() {
  python3 -c 'import json, sys; v = json.load(open(sys.argv[1]))["keys"][0][sys.argv[2]]; assert v; print(v)' \
    /root/bench-credentials.json "$1"
}
bench_ak="$(bench_key access_key)" && bench_sk="$(bench_key secret_key)" &&
  test -n "$bench_ak" && test -n "$bench_sk" &&
  export AWS_ACCESS_KEY_ID="$bench_ak" AWS_SECRET_ACCESS_KEY="$bench_sk"
```

Only if the previous block ended with `0`, create a new empty bucket for this run (use a new name
for every run and put the same name in `bench.json`):

```bash
(
  set -euo pipefail
  BUCKET="bench-it"
  python3 -c "import os, sys, boto3; from botocore.config import Config; boto3.client('s3', endpoint_url='http://127.0.0.1:8000', region_name='us-east-1', aws_access_key_id=os.environ['AWS_ACCESS_KEY_ID'], aws_secret_access_key=os.environ['AWS_SECRET_ACCESS_KEY'], config=Config(s3={'addressing_style':'path'})).create_bucket(Bucket=sys.argv[1])" "$BUCKET"
)
```

When invoking `warp`, `runner.py` keeps `AWS_ACCESS_KEY_ID` and `AWS_SECRET_ACCESS_KEY` from the
parent environment alongside `WARP_ACCESS_KEY` and `WARP_SECRET_KEY`, and redacts all four from
command transcripts.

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
  `n_observed` in `manifest.json`. Objects touched by the tail GETs of `warp put`
  (`put_tail_duration`) record access activity and therefore settle later.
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
if any file cannot be scanned) and write `<RUN_ID>.tar.gz` and its `SHA256SUMS` entry using two
separate renames (with rollback on handled errors). If interrupted between the two renames, a
replacement archive can coexist with the previous `SHA256SUMS`. Warp raw benchdata files
(`warp/put/warp-put.csv.zst`, `warp/get/warp-get.csv.zst`) are exempted.

```sh
rgw-tiering-bench pack --evidence <evidence-dir>
# or
rgw-tiering-bench pack --config bench.json --run <RUN_ID>
```

### `export`

Read an evidence directory and swap `<out>` (default `<evidence-dir>/graphs`) using two separate
renames (with rollback on handled errors; if interrupted between the two renames, the replacement
output directory can be absent):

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
- `1`: `collect.incomplete` present (checked before any other check), read/parse error, invalid or
  missing metadata, field mismatch, or publish failure.
- `2`: wrong argument count, missing/blank argument, non-empty/invalid `--out`, or missing
  `graphs/settle_summary.csv`.

### Teardown

Stop `ingress` before `agent`, then remove the Prometheus container (and stop `vstart` if used):

```sh
docker compose --env-file .env -f compose.yaml -f compose.vstart.yaml --profile ingress down
docker compose --env-file .env -f compose.yaml -f compose.vstart.yaml --profile agent down
docker rm -f bench-prom
```

## 5. Comparing agent vs native lifecycle

Run both benchmarks on the same cluster with matching `object_count` (`10000`), `object_size`
(`4KiB`), `put_concurrent`, `list_interval_s` (`10`), and `day_seconds` (`60`), each against a new
empty bucket placed on `intelligent-tiering`. Rest at least `stall_window_s` between runs and
confirm `ceph -s` health matches before starting the second run.

### Run A: `agent`

Use a bucket with no lifecycle configuration, the Lua sender installed, and fresh Compose
containers restarted as in section 3 (`down` -> admin `mode set --day-seconds 60` -> `up`). Run:
`preflight` -> `warp put` -> `wait --phase settle` -> `collect` -> capture Grafana dashboards per
`grafana/links.txt` -> `pack`.

### Run B: `lifecycle`

1. Stop all tiering containers on every host (`docker compose --profile agent down` and
   `--profile ingress down`); `preflight` checks `docker ps --filter name=^rgw-tiering-` and fails
   if any container is running.
2. Back up any existing `postrequest` Lua script and explicit `client.rgw`
   `rgw_lc_debug_interval` into a new private directory, verify both backup files are non-empty,
   then remove the script and set `rgw_lc_debug_interval` to `60` (`preflight` requires
   `radosgw-admin script get --context=postrequest` to exit `0` with stdout
   `no script exists for context: postrequest`):

   ```bash
   (
     set -euo pipefail
     umask 077
     backup_dir="$(mktemp -d /root/bench-backup.XXXXXX)"
     printf 'Backup directory: %s\n' "$backup_dir"
     radosgw-admin script get --context=postrequest > "$backup_dir/postrequest.lua"
     ceph config dump --format json > "$backup_dir/ceph-config-dump.json"
     test -s "$backup_dir/postrequest.lua"
     test -s "$backup_dir/ceph-config-dump.json"
     radosgw-admin script rm --context=postrequest
     ceph config set client.rgw rgw_lc_debug_interval 60
   )
   ```

   If `postrequest.lua` says `no script exists for context: postrequest`, there is no script to
   restore.
3. Only if the previous block ended with `0`, restart RGW and wait for it to answer requests:

   ```sh
   ceph orch restart rgw.<service>
   ```

4. Create a new empty bucket placed on `intelligent-tiering` and apply
   [bench/compose/config/lifecycle.json](../../bench/compose/config/lifecycle.json) (transitions
   `STANDARD` to `COLD` at `Days: 1`):

   ```sh
   aws --endpoint-url http://<rgw-endpoint> s3api put-bucket-lifecycle-configuration \
     --bucket <bucket> --lifecycle-configuration file://bench/compose/config/lifecycle.json
   ```

5. For each RGW daemon, find the identifier accepted by `ceph config show <who> rgw_lc_debug_interval`
   (try `client.<daemon_name>`, then `<daemon_name>`); every daemon must print `60`. Put those
   identifiers into `rgw_daemons`.
6. Configure `bench.json` for `system: "lifecycle"`:
   - `bucket`: set to the new empty bucket created in step 4 (do not reuse Run A's populated bucket).
   - `provenance_file`: same copied `provenance.json` as Run A (still required for `lifecycle`).
   - `lifecycle_config_file`: path to `lifecycle.json` (strictly validated: one `Enabled` rule,
     `Filter: {"Prefix": ""}`, strictly increasing `Days >= 1` and storage-class order, last
     transition matching `target_storage_class`).
   - `rgw_daemons`: non-empty list of unique daemon identifiers (`preflight` reads
     `rgw_lc_debug_interval`, `rgw_lc_max_worker`, `rgw_lc_max_wp_worker`, `rgw_lc_max_objs`,
     `rgw_lifecycle_work_time`, and `rgw_lc_lock_max_time` and requires matching
     `rgw_lc_debug_interval` across daemons).
   - `target_storage_class`: must equal the last element of `storage_classes` (`"COLD"` for
     `["STANDARD", "COLD"]`).
   - `hosts[].components`: explicit empty array `[]` on every host.
   - `agent_config_in_container`: omitted or empty.
7. Run the settle-only pipeline: `preflight` -> `warp put` -> `wait --phase settle` -> `collect` ->
   capture Grafana dashboards per `grafana/links.txt` -> `pack`. (`warp get` and
   `wait --phase resettle` exit `2` when `system` is `"lifecycle"`.)
8. Restore the exact state saved in step 2 using the `<backup-dir>` printed there: check
   `<backup-dir>/ceph-config-dump.json` for a prior explicit `client.rgw` /
   `rgw_lc_debug_interval` entry — run `ceph config set client.rgw rgw_lc_debug_interval <old-value>`
   if one existed, or `ceph config rm client.rgw rgw_lc_debug_interval` only if it was not set —
   restart RGW. If a script existed before step 2, restore it without the newline that `script get`
   appends:

   ```bash
   (
     set -euo pipefail
     head -c -1 <backup-dir>/postrequest.lua > <backup-dir>/restore.lua
     radosgw-admin script put --context=postrequest --infile=<backup-dir>/restore.lua
   )
   ```

### Export and compare

Export both runs and run `compare` (see section 4 for flags and exit codes):

```sh
rgw-tiering-bench export --evidence <run-a-dir>
rgw-tiering-bench export --evidence <run-b-dir>
rgw-tiering-bench compare --evidence <run-a-dir> --evidence <run-b-dir> --out <out-dir>
```

### Final cleanup

After copying evidence from both runs, remove the benchmark user and its private credentials file:

```bash
(
  set -euo pipefail
  radosgw-admin user rm --uid=bench --purge-data
  rm -f /root/bench-credentials.json
)
```
