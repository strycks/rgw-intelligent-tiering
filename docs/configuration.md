# Configuration

Each service reads its configuration from a strict JSON file (except the sender, which is a Lua
table inside `sender/postrequest.lua`). Unknown keys, duplicate keys, wrong types, and trailing
data are rejected. `agent` and `ingress` must use the same `state_pool`, `control_pool`,
`counter_pool`, `schedule_pool`, and `base_namespace`; customizing only one side silently separates
their data.

- `agent` and `ingress` parse JSON through `core/include/tiering/strict_json.h`, which also
  rejects `null` and invalid UTF-8 ([ADR 0002](adr/0002-strict-json-configuration.md)).
- `transitiond` parses flat JSON through `transitiond/daemon/config_json.h`, which rejects
  duplicate keys, `null`, `\u` escapes, floats, negative numbers, nested objects, non-string
  arrays, trailing commas, leading zeros, and files larger than 64 KiB.

---

## Agent

Parsed by `agent/src/config.cc` (defaults in `agent/include/tiering/agent/config.h`). Subcommand
`mode` checks the Ceph identity/conf/keyring paths, `state_pool`, `base_namespace`, and the two
RADOS timeout keys, and still parses the full file—rejecting unknown keys, wrong types for any
key, malformed `policy`, and empty `ceph_cluster`. At startup with `tiering.mode`, `agent` also
requires `close_grace_ms < day_seconds * 1000`, `scheduler_tick_ms <= day_seconds * 1000`, and
`lease_ms` greater than both RPC timeouts.

| Key | Type | Default | Limits | Effect |
|---|---|---|---|---|
| `ceph_cluster` | string | `"ceph"` | non-empty | Ceph cluster name passed to `librados` |
| `ceph_conf` | string | *(required)* | existing path, no NUL | Path to `ceph.conf` |
| `ceph_identity` | string | *(required)* | starts with `"client."` | CephX identity |
| `keyring_path` | string | *(required)* | existing path, no NUL | Path to CephX keyring |
| `state_pool` | string | *(required)* | non-empty | Pool holding `tiering.mode` and object state |
| `control_pool` | string | *(required)* | non-empty; distinct from other 3 pools | Pool holding bucket control records |
| `counter_pool` | string | *(required)* | non-empty | Pool holding per-ingress counters |
| `schedule_pool` | string | *(required)* | non-empty | Pool holding day-indexed schedule entries |
| `base_namespace` | string | `"tiering-v1"` | `^[a-z0-9][a-z0-9-]{0,62}$` | Prefix for `<base>-d<day_seconds>` |
| `ingress_ids_file` | string | *(required)* | existing file; one canonical decimal ID `1..4294967295` per line | Ingress IDs read and GC'd (whole-line `#` comments and blank lines skipped, duplicates rejected) |
| `transition_socket` | string | *(required)* | starts with `'/'`, RPC needs <108 bytes without NUL | Unix socket path of `transitiond` |
| `policy` | object | *(required)* | see [Policy](#policy) | Tiering policy rules |
| `rados_osd_op_timeout_seconds` | int | `30` | `1..600` | `librados` OSD operation timeout |
| `rados_mon_op_timeout_seconds` | int | `5` | `1..600` | `librados` monitor operation timeout |
| `transition_dial_timeout_ms` | int | `5000` | `100..60000` | Unix socket connect timeout for `transitiond` |
| `discover_rpc_timeout_ms` | int | `10000` | `100..600000` | Timeout per `DISCOVER` RPC |
| `transition_rpc_timeout_ms` | int | `1800000` | `1000..86400000` | Timeout per `TRANSITION` RPC |
| `lease_ms` | int | `3600000` | `1001..86400000`; `>` both RPC timeouts | Duration of a `PENDING` transition lease |
| `transition_requeue_delay_ms` | int | `60000` | `1000..lease_ms-1` | Shortened lease delay after definite refusal (`OVERLOADED`, `SHUTTING_DOWN`, `RETRYABLE`) |
| `transition_max_attempts` | int | `3` | `1..20` | Max `TRANSITION` RPC attempts per claim |
| `transition_lane_size` | int | `1` | `1..256` | Worker threads in `TransitionLane` (keep below `transitiond` `worker_threads`) |
| `transition_lane_capacity` | int | `64` | `1..65536` | Bounded queue capacity of `TransitionLane` |
| `retry_base_ms` | int | `200` | `1..60000` | Initial backoff between `TRANSITION` retries |
| `retry_max_ms` | int | `5000` | `retry_base_ms..600000` | Maximum backoff between `TRANSITION` retries |
| `worker_count` | int | `2` | `1..256` | Fast evaluation worker threads |
| `queue_capacity` | int | `64` | `1..65536` | Bounded job queue between scheduler and workers |
| `scheduler_tick_ms` | int | `60000` | `100..86400000` | Tick interval in `run` mode |
| `scheduler_relist_interval_ms` | int | `0` | `0` or `1000..86400000` | Periodic full schedule relist interval (`0` = only at startup and day change) |
| `schedule_page_size` | int | `256` | `1..10000` | Keys requested per schedule/reconcile OMAP page |
| `close_grace_ms` | int | `600000` | `1000..INT64_MAX` | Delay (whole seconds, rounded down) after a day ends before it closes (`closed_day`) |
| `reconcile_ops_per_sec` | int | `100` | `1..100000` | Rate limit for `reconcile` (1 token per op or per 1000 listed OIDs) |
| `metrics_interval_ms` | int | `10000` | `100..3600000` | Interval for `metrics` JSON lines on stdout |
| `shutdown_grace_ms` | int | `30000` | `0..600000` | Drain grace after closing the job queue on stop |
| `gc_after_days` | int | `1` | `1..3650` | Minimum days before tombstone GC or bucket purge |
| `gc_spread_days` | int | `7` | `1..365` | Days over which tombstone GC is spread via FNV-1a |
| `dispatch_rate_per_sec` | int | `200` | `0..100000` | Scheduler jobs/s, initially full token bucket (`0` disables limiting) |
| `transitiond_breaker_failures` | int | `5` | `0..1000` | Consecutive `transitiond` failures to open breaker (`0` disables) |
| `transitiond_breaker_open_base_ms` | int | `1000` | `100..600000` | Base open-breaker backoff |
| `transitiond_breaker_open_max_ms` | int | `60000` | `open_base_ms..3600000` | Max open-breaker backoff |
| `holdoff_base_ms` | int | `10000` | `1000..3600000` | Base per-key backoff after a `dropped` job |
| `holdoff_max_ms` | int | `600000` | `holdoff_base_ms..86400000` | Max per-key drop holdoff backoff |
| `holdoff_max_entries` | int | `100000` | `0..10000000` | Max entries in holdoff table (`0` disables) |
| `drop_log_interval_ms` | int | `60000` | `1000..3600000` | Interval between `drop_summary` lines in `run` mode |
| `drop_log_full_per_interval` | int | `20` | `0..1000000` | Full `dropped` job logs per reason per interval (`0` suppresses all until summary) |
| `scheduler_scan_concurrency` | int | `8` | `1..256` | Prefetch window of schedule first-page reader threads |
| `schedule_reap_workers` | int | `4` | `1..256` | Background empty-OID reaper threads |
| `schedule_reap_ops_per_sec` | int | `100` | `0..100000` | Shared removal rate (`0` disables limiting) |
| `schedule_reap_queue_capacity` | int | `262144` | `1..4194304` | Bounded reaper queue capacity |
| `agent_shard_count` | int | `1` | `1..65536` | Static agent shard count (`1` disables filtering) |
| `agent_shard_index` | int | `0` | `0..agent_shard_count-1` | Schedule shard handled by this agent (`S mod N == i`) |

---

## Policy

Parsed by `core/src/policy_json.cc` and validated by `core/src/policy.cc`. All struct defaults
for `ewma_alpha`, `tiers`, `defer_days`, and `max_eval_horizon_days` fail validation, so every
valid policy must specify them.

| Key | Type | Default | Limits | Effect |
|---|---|---|---|---|
| `ewma_alpha` | float | `0.0` *(invalid)* | finite, `(0, 1)` | EWMA weight for new accesses and decay factor `1 - alpha` |
| `tiers` | array | `[]` *(invalid)* | `1..8` objects | Ordered hot-to-cold tier list (see [Policy tiers](#policy-tiers)) |
| `min_object_size_bytes` | int | `0` | `>= 0` | Objects smaller than this are deferred with `too_small` |
| `defer_days` | int | `0` *(invalid)* | `1..3650` | Days until re-evaluation after a blocked or failed transition |
| `max_eval_horizon_days` | int | `0` *(invalid)* | `1..36500` | Maximum lookahead for `next_eval_day` |

---

## Policy tiers

Each entry of `policy.tiers` is parsed by `core/src/policy_json.cc` and validated by
`core/src/policy.cc`.

| Key | Type | Default | Limits | Effect |
|---|---|---|---|---|
| `storage_class` | string | `""` *(invalid)* | 1..128 ASCII `0x21..0x7E`, unique | Canonical RGW storage class name for this tier |
| `also_matches` | array of string | `[]` | each 1..128 ASCII `0x21..0x7E`, unique | Extra storage class names treated as already in this tier |
| `min_score` | float | `0.0` | finite, strictly decreasing; last must be `0`, others `> 0` | Minimum score required for this tier |

---

## Ingress

Parsed and validated by `ingress/src/config.cc` (defaults in
`ingress/include/tiering/ingress/config.h`). Every key is optional in JSON; defaults apply when
omitted. `ingress_id_file` must contain one canonical decimal `1..4294967295` with at most one trailing
newline and no spaces, tabs, `\r`, or comments (`<= 64` bytes).
Each `max_attempts` includes the first try. A control read can exhaust the budget before
creation. Elapsed limits gate new attempts and cannot interrupt a blocking call. In the table
below, `safe ms` is `9223372036854` ms and `safe s` is `9223372036` s (the largest values that
avoid nanosecond `int64` overflow).

| Key | Type | Default | Limits | Effect |
|---|---|---|---|---|
| `ingress_id_file` | string | `"/etc/rgw-tiering/ingress-id"` | absolute path | File holding this process's unique numeric ingress ID |
| `socket_path` | string | `"/run/rgw-tiering/access.sock"` | absolute, `< 108` bytes | Unix datagram socket bound with mode `0666` |
| `lock_path` | string | `"/run/rgw-tiering/ingress.lock"` | absolute path | Exclusive `flock` file preventing duplicate local instances |
| `worker_shard_cnt` | int | `4` | `1..256` | Number of counter/flush worker pairs |
| `max_identity_bytes` | int | `4096` | `1..4096` | Max accepted `RGWA` payload size |
| `event_queue_capacity` | int | `1024` | `> 0` | Bounded queue between receiver and each counter worker |
| `flush_queue_capacity` | int | `1` | `> 0` | Bounded queue between each counter and flush worker |
| `flush_interval_ms` | int | `5000` | `> 0` safe ms | Interval between handoff attempts |
| `active_max_keys` | int | `4096` | `> 0` | Max distinct keys in a counter worker's active map |
| `active_max_identity_bytes` | int | `4194304` | `>= max_identity_bytes` | Max identity bytes in a counter worker's active map |
| `batch_max_keys` | int | `256` | `> 0` | Max keys per counter-object RADOS chunk |
| `batch_max_bytes` | int | `1048576` | `>= max_identity_bytes` | Chunk target (`key + 52` per entry), one entry may exceed it |
| `retry_base_ms` | int | `100` | `> 0` safe ms | Initial exponential retry backoff |
| `retry_max_ms` | int | `5000` | `>= retry_base_ms` | Maximum exponential retry backoff |
| `handoff_max_attempts` | int | `100` | `>= 1` | Max attempts handing a frozen batch to `flush_queue`; by default the time limit is reached first ([slow storage](operations/runbook.md#lost-counts-on-slow-storage)) |
| `handoff_max_elapsed_ms` | int | `60000` | `> 0` safe ms | Elapsed time limit for batch handoff retries; differs from Go ([ADR 0009](adr/0009-ingress-handoff-limits.md)) |
| `control_max_attempts` | int | `5` | `>= 1` | Max attempts reading/creating/renaming bucket control |
| `control_max_elapsed_ms` | int | `10000` | `> 0` safe ms | Elapsed time limit for bucket control resolution |
| `counter_read_max_attempts` | int | `5` | `>= 1` | Max attempts reading a counter chunk |
| `counter_read_max_elapsed_ms` | int | `10000` | `> 0` safe ms | Elapsed time limit for counter chunk reads |
| `counter_set_max_attempts` | int | `5` | `>= 1` | Max attempts writing a counter chunk |
| `counter_set_max_elapsed_ms` | int | `10000` | `> 0` safe ms | Elapsed time limit for counter chunk writes |
| `counter_cas_conflict_max_attempts` | int | `5` | `1..100` | Max read-modify-CAS rounds including the first |
| `schedule_max_attempts` | int | `3` | `>= 1` | Max attempts inserting schedule hints |
| `schedule_max_elapsed_ms` | int | `10000` | `> 0` safe ms | Elapsed time limit for schedule hint inserts |
| `shutdown_grace_ms` | int | `10000` | `> 0` safe ms | Drain deadline after `SIGINT`/`SIGTERM` |
| `ceph_cluster` | string | `"ceph"` | non-empty | Ceph cluster name |
| `ceph_conf` | string | `"/etc/ceph/ceph.conf"` | absolute path | Path to `ceph.conf` |
| `ceph_identity` | string | `""` | not `"CHANGE-ME"` | CephX identity (empty uses `librados` default) |
| `keyring_path` | string | `""` | not `"CHANGE-ME"` | CephX keyring path |
| `state_pool` | string | `"tiering-state"` | non-empty | Pool holding `tiering.mode` |
| `control_pool` | string | `"tiering-control"` | non-empty; distinct from other 3 pools | Pool holding bucket control records |
| `counter_pool` | string | `"tiering-cnt"` | non-empty | Pool holding per-ingress counters |
| `schedule_pool` | string | `"tiering-schedule"` | non-empty | Pool holding day-indexed schedule entries |
| `base_namespace` | string | `"tiering-v1"` | `^[a-z0-9][a-z0-9-]{0,62}$` | Prefix for `<base>-d<day_seconds>` |
| `rados_osd_op_timeout_seconds` | int | `0` | `>= 0` safe s | `librados` OSD timeout (`0` keeps Ceph default) |
| `rados_mon_op_timeout_seconds` | int | `5` | `>= 0` safe s | `librados` monitor timeout (`0` keeps Ceph default) |

---

## Transitiond

Parsed and validated by `transitiond/daemon/config.cc` (defaults in `transitiond/daemon/config.h`).
All keys except `index_lookup` and `log_discover` are required in the JSON file (empty strings
are allowed where listed).

| Key | Type | Default | Limits | Effect |
|---|---|---|---|---|
| `socket_path` | string | *(required)* | absolute, `<= 107` bytes, no NUL | Unix stream socket path |
| `socket_mode` | string | *(required)* | 4 octal digits starting with `0`, not world-writable | Socket file permissions |
| `lock_path` | string | *(required)* | absolute path | Exclusive `flock` file for single instance |
| `worker_threads` | int | *(required)* | `1..256` | Threads serving both `DISCOVER` and `TRANSITION` |
| `accept_queue_capacity` | int | *(required)* | `1..4096` | Bounded queue between acceptor and workers |
| `request_read_timeout_ms` | int | *(required)* | `100..600000` | Deadline to read full request after dequeue |
| `response_write_timeout_ms` | int | *(required)* | `100..600000` | Deadline to write full response |
| `shutdown_grace_ms` | int | *(required)* | `1000..3600000` | Wait for active workers on stop (`_Exit(3)` after expiry) |
| `metrics_interval_ms` | int | *(required)* | `1000..3600000` | Interval for `metrics` JSON lines on stdout |
| `allowed_placement_ids` | array of string | *(required)* | non-empty; unique; 1..128 ASCII `0x21..0x7E` | Restricts `TRANSITION` only. Protect `DISCOVER` via socket access |
| `allowed_storage_classes` | array of string | *(required)* | non-empty; unique; 1..128 ASCII `0x21..0x7E` | Target classes outside this list return `INVALID_REQUEST` |
| `ceph_cluster` | string | *(required)* | non-empty | Ceph cluster name |
| `ceph_conf` | string | *(required)* | absolute path | Path to `ceph.conf` |
| `ceph_identity` | string | *(required)* | starts with `"client."`, no `"CHANGE-ME"` | CephX identity |
| `keyring_path` | string | *(required)* | absolute path, no `"CHANGE-ME"` | Path to CephX keyring |
| `admin_socket_path` | string | *(required)* | `""` or absolute `<= 107` bytes, no NUL | Ceph admin socket path (`""` disables) |
| `debug_rgw` | string | *(required)* | `N` or `N/M`, each `0..20`, no leading zero | RGW debug log level |
| `rgw_realm` | string | *(required)* | no NUL (may be `""`) | Multi-site realm name |
| `rgw_zonegroup` | string | *(required)* | no NUL (may be `""`) | Multi-site zonegroup name |
| `rgw_zone` | string | *(required)* | no NUL (may be `""`) | Multi-site zone name |
| `rados_osd_op_timeout_seconds` | int | *(required)* | `0..3600` | Overrides `rados_osd_op_timeout` (`0` disables) |
| `rados_mon_op_timeout_seconds` | int | *(required)* | `0..3600` | Overrides `rados_mon_op_timeout` (`0` disables) |
| `index_lookup` | string | `"point"` | `"point"` or `"list"` | Bucket index lookup mode (`"list"` disables point read) |
| `log_discover` | bool | `false` | `true` or `false` | Emit one JSON `discover` line per `DISCOVER` request |

---

## Sender

Configured in the `local cfg` table of `sender/postrequest.lua` and consumed by
`sender/rgw_tiering_sender.c`. These are intended settings. Lua ignores extra keys.

| Key | Type | Default | Limits | Effect |
|---|---|---|---|---|
| `enabled` | bool | `true` | `true` or `false` | After reload, false or nil disables capture |
| `native_module_path` | string | `"/opt/rgw-tiering/rgw_tiering_sender.so"` | `"CHANGE-ME"` disables loading | Path to `rgw_tiering_sender.so` loaded via `package.loadlib` |
| `socket_path` | string | `"/run/rgw-tiering/access.sock"` | absolute, `< 108` bytes, no NUL | Unix datagram socket path of `ingress` |
| `max_identity_bytes` | int | `4096` | non-integer, `<= 0` or `> 4096` defaults to `4096` | Max encoded `RGWA` payload length |
