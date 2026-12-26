# ADR 0008: Benchmark Harness Changes for Ceph v21.2.2

## Status

Accepted

## Context

The Go benchmark harness targeted Ceph Reef `18.2.5`. This repository targets Ceph Umbrella
`21.2.2`. Before updating `rgw_tiering_bench/queries.json` and `preflight.py`, every Ceph metric
and lifecycle probe option was checked against a live Ceph `21.2.2` (`8d786039e2c2`) `vstart`
cluster running `mgr/prometheus` and `ceph-exporter`.

## Decision

1. **Expected Ceph version:** `preflight.check_ceph_versions` requires `21.2.2` instead of
   `18.2.5`.
2. **RGW latency metrics:** keep query IDs `rgw_get_lat` and `rgw_put_lat`, units, and descriptions
   unchanged, and switch their expressions and declared `metrics` lists to the names exported by
   Ceph `21.2.2`'s `ceph-exporter`:
   - `rgw_get_lat`: `ceph_rgw_op_get_obj_lat_sum` / `ceph_rgw_op_get_obj_lat_count` (replaces
     `ceph_rgw_get_initial_lat_sum` / `ceph_rgw_get_initial_lat_count`).
   - `rgw_put_lat`: `ceph_rgw_op_put_obj_lat_sum` / `ceph_rgw_op_put_obj_lat_count` (replaces
     `ceph_rgw_put_initial_lat_sum` / `ceph_rgw_put_initial_lat_count`).
3. **Unchanged metrics confirmed on Ceph v21.2.2:**
   - From `mgr/prometheus`: `ceph_pool_metadata`, `ceph_pool_objects`, `ceph_pool_stored`,
     `ceph_pool_rd`, `ceph_pool_wr`, `ceph_pool_rd_bytes`, `ceph_pool_wr_bytes`,
     `ceph_health_status`.
   - From `ceph-exporter`: `ceph_rgw_req`, `ceph_osd_op_r_latency_sum`,
     `ceph_osd_op_r_latency_count`, `ceph_osd_op_w_latency_sum`, `ceph_osd_op_w_latency_count`.
   - Defined in `mgr/prometheus` `OSD_STATS` (emitted once OSD perf stats are populated):
     `ceph_osd_commit_latency_ms`.
   - `node_*` metrics come from `node_exporter` (unchanged by Ceph version).
4. **Lifecycle probes confirmed unchanged on Ceph v21.2.2:**
   - All six options queried via `ceph config show <daemon> <opt>` exist and return values:
     `rgw_lc_debug_interval`, `rgw_lc_max_worker`, `rgw_lc_max_wp_worker`, `rgw_lc_max_objs`,
     `rgw_lifecycle_work_time`, `rgw_lc_lock_max_time`.
   - `radosgw-admin script get --context=postrequest` exits `0` with stdout
     `no script exists for context: postrequest` when no script is installed.

## Consequences

- `rgw-tiering-bench` rejects clusters not running Ceph `21.2.2`.
- Output file names (`prom/rgw_get_lat.csv`, `prom/rgw_put_lat.csv`) and query IDs stay identical
  to the Go version.
- `rgw-tiering-bench` uses `boto3` as its S3 client for bucket checks and object listings.

## Differences Left As-Is vs Go

- Whole command output is buffered in memory before inline vs sidecar selection (same as Go).
- Integers above `2^53` stay exact in Python log parsing (Go converts them to `float64`).
- `&` is emitted literally instead of `\u0026` in `phases.jsonl` and runner transcripts.
- Single-dash flags (for example `-evidence`) are not accepted; only full double-dash flags are
  accepted (abbreviations are disabled).
- Log timestamps normalize timezone offsets to UTC `Z` instead of preserving offsets like `+01:00`.
- `{}` as a line in `phases.jsonl` is rejected as an error (Go accepts zero time).
- A slow S3 server that drips data continuously within one `list_objects_v2` page can exceed the
  remaining listing deadline (connect and read timeouts are split across the remaining budget with
  `total_max_attempts: 1`, and deadlines are checked between pages).
