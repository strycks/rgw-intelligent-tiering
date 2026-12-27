# Operations runbook

Reference for logs, metrics, operator commands, and common error recovery across `transitiond`,
`ingress`, `agent`, and `sender`. Deployment, upgrade, mode switch, and removal live in
[deployment.md](deployment.md).

## 1. Operator commands

| Task | Command |
|---|---|
| Check global day length | `rgw-tiering-agent mode get --config /opt/rgw-tiering/agent/config.json` |
| Inspect one object (read-only) | `rgw-tiering-agent inspect --config /opt/rgw-tiering/agent/config.json --bucket-instance "$instance" --key-hex "$hex"` |
| Evaluate one object now (`day=-1`, may move) | `rgw-tiering-agent eval --config /opt/rgw-tiering/agent/config.json --bucket-instance "$instance" --key-hex "$hex"` |
| Run one closed-day pass | `rgw-tiering-agent once --config /opt/rgw-tiering/agent/config.json` |
| Preview repair and bucket purge | `rgw-tiering-agent reconcile --config /opt/rgw-tiering/agent/config.json --dry-run` |
| Apply repair and bucket purge | `rgw-tiering-agent reconcile --config /opt/rgw-tiering/agent/config.json` |
| Test `transitiond` discovery | `rgw-tier-transition-cli --socket /run/rgw-tiering/transition/transition.sock --op discover --bucket "$bucket" --bucket-id "$instance" --object "$key"` |

Add `--tenant "$tenant"` to `inspect` and `eval` for tenanted buckets.
For a versioned key, hex-encode `object_name || 0xFF || version_id` (see
[protocol.md](../protocol.md#3-storage-key-k)). For example, `"key"` is `6b6579`.

## 2. Log events

### `rgw-tier-transitiond` (stdout JSON)

| `event` | Meaning |
|---|---|
| `ready` | Listening. Fields include daemon constant `version` (1.0.0), `worker_threads`, `socket_path`, `test_hooks`. |
| `transition` | One finished `TRANSITION` request (reply attempt can fail); fields: `job_id`, `outcome`, `error_code`, `duration_us`, `size`, `target`, `storage_class`, `decision`, `lookup`, `lookup_us`, `precheck_us`, `copy_us`. |
| `discover` | Emitted only when `log_discover` is `true`; fields: `job_id`, `outcome`, `error_code`, `duration_us`, `lookup`, `lookup_us`. |
| `metrics` | Periodic snapshot every `metrics_interval_ms` and once at clean shutdown. |
| `shutdown_begin` | Acceptor stopped and socket unlinked; draining active workers. |
| `shutdown_clean` | All workers finished and SAL closed cleanly (exit `0`). |
| `shutdown_forced` | Grace expired with active workers, possibly reading sockets. `inflight` counts guarded transitions. |

Daemon logs, including readiness and shutdown, can be dropped.

### `rgw-tiering-agent` (stdout JSON)

| `event` | Meaning |
|---|---|
| `startup` | Effective day length, namespace, worker/lane/guard/shard settings, ingress IDs, and policy. |
| `job` | One processed job; includes `path`, `result`, `drop_reason`, `discover_outcome`, `transition_outcome`, `target`, `blocked_reason`, `revived`, `hint_moved`, `entry_deleted`, `state_deleted`, `counters_deleted`, `gen_before`/`gen_after`, `score_before`/`score_after`, `delta`, `k`, `next_eval_day`, `duration_ms`, `lease_requeued`, `lane_wait_ms`, `drop_detail`. |
| `diag` | Low-level RADOS, scheduler, or `closed_day` warning/error (`component`, `op`, `oid`, `key_hex`, `error`). |
| `drop_summary` | Emitted every `drop_log_interval_ms` and at shutdown when drops occurred; fields: `drop_reason`, `interval_ms`, `logged`, `suppressed`. |
| `metrics` | Periodic snapshot every `metrics_interval_ms` and at shutdown. |
| `once_summary` | End of `once`: `jobs`, `committed`, `conflict`, `deferred`, `dropped`. |
| `reconcile_hint` | Candidate for today. `inserted` means successful insert, possibly redundant. |
| `reconcile_purge` | One due deleted bucket (`state_oids`, `counter_oids`, `schedule_oids`, `removed`, `errors`, `purged`). |
| `reconcile_summary` | End of `reconcile`: totals for controls, counter OIDs, keys, hints, errors, deleted/due/purged buckets, removed OIDs, and pages. |
| `mode` / `mode_set` | Output of `mode get` and `mode set`. |
| `inspect` | Output of `inspect` (`state`, `tot`, `today`, `closed_day`, `schedule_days`). |
| `startup_error` / `inspect_error` | `step` and `error` on stdout. Usage diagnostics go to stderr. |
| `shutdown` | Successful end of `run`. |

### `rgw-tiering-ingress` (text)

Metrics and the final `Shutdown complete.` go to stdout, everything else to stderr.

- Startup lines report `ID`, `Workers`, pools, `DaySeconds`, `Namespace`, and
  `Ingress service ready on socket:`.
- Every 10 seconds and at shutdown (not after a forced exit):
  `[YYYY-MM-DDTHH:MM:SSZ] INGRESS_METRICS: {...}`.
- A parked worker logs `worker parked: worker=... phase=... class=... cause=...`.

## 3. Metrics

### How to read the counters

Agent transition outcomes and ingress schedule errors count attempts. Use job results
for drops, since a transition path can fail. In `run`, check each interval's `drop_summary`
for suppressed job lines. Ingress credits `committed_counter_delta` before scheduling.
`unresolved_delta` is uncertain, not confirmed loss. `control_name_conflict`,
`control_retry_attempts` and `resource_errors` always read zero.

### `rgw-tier-transitiond`

- **State and queues:** `ready`, `inflight`, `queue_depth`, `busy_workers`.
- **Connections and framing:** `connections_accepted`, `requests_truncated`, `requests_invalid`,
  `requests_timed_out`, `response_write_failures`, `overloaded`, `shutting_down_replies`.
- **Operations and outcomes:** `discover_total`, `transition_total`, `outcome_discovered`,
  `outcome_completed`, `outcome_already_in_target`, `outcome_stale`, `outcome_not_found`,
  `outcome_busy`, `outcome_retryable`, `outcome_unknown`, `outcome_invalid_request`,
  `outcome_unsupported`, `outcome_internal_error`.
- **Throughput and timing:** `completed_bytes`, `transition_duration_us_sum`,
  `transition_duration_us_max`, `index_lookup_us_sum`, `index_lookup_us_max`,
  `transition_precheck_us_sum`, `transition_precheck_us_max`, `transition_copy_us_sum`,
  `transition_copy_us_max`.
- **Index lookup paths:** `lookup_point`, `lookup_point_not_found`, `lookup_fallback_absent`,
  `lookup_fallback_pending`, `lookup_fallback_mismatch`, `lookup_fallback_error`, `lookup_list`.
- **Logging:** `log_records_dropped`, `log_write_errors`.

### `rgw-tiering-agent`

- **Scheduling and queues:** `passes`, `jobs_pushed`, `jobs_done`, `queue_len`, `inflight`,
  `schedule_oid_listings`, `schedule_due_oids`, `schedule_oid_foreign`, `oid_unparsed`,
  `list_error`, `schedule_oid_removed`, `entry_delete_error`.
- **Paths and results:** `path_defer_pending`, `path_k0`, `path_recalc`, `path_transition`,
  `path_resume`, `path_tombstone`, `path_dropped`, `path_no_data`, `path_gc_wait`, `path_gc`,
  `path_bucket_deleted`, `result_committed`, `result_conflict`, `result_deferred`,
  `result_dropped`.
- **Transition outcomes:** `outcome_COMPLETED`, `outcome_ALREADY_IN_TARGET`, `outcome_STALE`,
  `outcome_NOT_FOUND`, `outcome_BUSY`, `outcome_OVERLOADED`, `outcome_RETRYABLE`,
  `outcome_UNKNOWN`, `outcome_INVALID_REQUEST`, `outcome_UNSUPPORTED`, `outcome_INTERNAL_ERROR`,
  `outcome_SHUTTING_DOWN`.
- **GC and caches:** `gc_state_deleted`, `gc_counter_deleted`, `gc_counter_conflict`,
  `bucket_marked_deleted`, `pending_cache_hit`, `transition_requeued`, `transition_lane_queued`,
  `transition_lane_active`, `discover_rpc_calls`, `rados_permanent`.
- **Guards and logging:** `breaker_open`, `breaker_opens`, `breaker_rejected`, `holdoff_skipped`,
  `holdoff_entries`, `holdoff_full`, `dispatch_throttled`, `job_log_suppressed`.
- **Reaper:** `schedule_reap_enqueued`, `schedule_reap_queue_full`,
  `schedule_reap_version_mismatch`, `schedule_reap_errors`, `schedule_reap_pending`.

### `rgw-tiering-ingress`

- **Packets and drops:** `received_packets`, `valid_events`, `invalid_truncated_packets`,
  `worker_queue_drop`, `active_limit_drop`, `delta_overflow_drop`.
- **Queues and handoff:** `active_keys`, `active_identity_bytes`, `event_queue_depth`,
  `frozen_queue_depth`, `handoff_retry_attempts`, `handoff_retry_exhausted`,
  `dropped_delta_handoff`.
- **Bucket control:** `control_cache_entries`, `control_cache_hits`, `control_cache_misses`,
  `control_read_attempts`, `control_read_errors`, `control_create_attempts`,
  `control_create_errors`, `control_create_eexist`, `control_blocked_resharding`,
  `control_invalid`, `control_name_conflict`, `control_name_repair_attempts`,
  `control_name_repair_errors`, `control_retry_attempts`, `control_retry_exhausted`,
  `dropped_deltas_blocked_bucket`, `dropped_delta_control`, `control_deleted_bucket`,
  `dropped_deltas_deleted_bucket`.
- **Counters:** `read_attempts`, `read_errors`, `read_retry_exhausted`, `dropped_delta_read`,
  `set_attempts`, `set_errors`, `set_conflicts`, `set_conflict_retry_exhausted`,
  `dropped_delta_conflict`, `set_unknown`, `set_unknown_applied`, `set_unknown_not_applied`,
  `set_unknown_conflict`, `ghost_commits`, `set_retry_exhausted`, `dropped_delta_set`,
  `pending_prepared_chunks`, `committed_counter_delta`, `unresolved_delta`,
  `shutdown_dropped_delta`, `invalid_counter_resets`, `invalid_counter_delta_dropped`.
- **Schedule and daemon state:** `schedule_attempts`, `schedule_errors`, `schedule_missing`,
  `schedule_retry_exhausted`, `completed_batches`, `last_batch_size`, `last_flush_duration_ms`,
  `permanent_errors`, `resource_errors`, `parked_workers`, `shutdown_incomplete`, `ready_state`.

## 4. What to do for each error

### Agent `drop_reason` values

| `drop_reason` | Cause and action |
|---|---|
| `control_missing` | Bucket control OID absent in `control_pool`. Check `control_pool` name and ingress health. |
| `control_error`, `control_write`, `state_read`, `state_write`, `counter`, `schedule_insert`, `gc_counter_delete`, `gc_counter_unknown`, `cas_unknown` | Check RADOS health, caps, diagnostics and hints. For `counter` also check raw OMAP decimal bytes. |
| `rados_permanent` | Permanent RADOS error (`EACCES`, `EPERM`, `EINVAL`, `E2BIG`, `EOPNOTSUPP`, or unclassified read error). Check CephX caps and pool names. |
| `control_resharding`, `stale_shard_version`, `bad_shard`, `shard_mismatch` | Verify ACTIVE layout, restart stale ingress and agents. Reconcile cannot relocate old shards. Check for writes after purge. |
| `state_corrupt` | Check local encoding and raw state. Corrupt bytes can defeat `inspect`. |
| `clock_regression` | Host clock moved to a day earlier than `last_eval_day`. Fix NTP sync. |
| `cas_unknown_not_applied` | Readback saw prior bytes; check again before assuming no write occurred, because a timed-out write can still commit later. |
| `overflow` | Counter sum or day index overflowed `int64`. Inspect the counter OID for corrupt/huge values. |
| `score_invalid` | EWMA score became negative or non-finite. Check `policy.ewma_alpha` and state bytes. |
| `discover_breaker_open`, `transition_breaker_open` | Circuit breaker tripped on `transitiond` failures. Check `transitiond` status, socket permissions, and logs. |
| `discover_rpc`, `discover_no_snapshot`, `discover_<OUTCOME>` | Local cancellation, RPC failure or unexpected reply. Inspect `drop_detail` and `transitiond` logs. |
| `bucket_mark_conflict`, `bucket_mark_unknown` | Concurrent or ambiguous update marking bucket `DELETED`. Check control record with `rados` and retry. |
| `transition_lane_canceled` | Agent stopped while task waited in `TransitionLane`. Normal during shutdown. |
| `transition_day_changed` | Day rolled over while task waited in `TransitionLane`. Check for a surviving hint. |

### Agent exit codes

- `0` can include job drops and reconcile errors. Check `once_summary`, `reconcile_summary.errors`,
  job result, transition outcome, pending state and `entry_deleted` even after commit.
- `1` includes missing control in `inspect` (a job drop in `eval`) and connection failures.
- `2`: CLI usage, config validation, `validate_ds`, `read_ingress_ids`, or corrupt `tiering.mode`.

### Ingress errors and exit codes

- **Exit `1`:** bad config, invalid `ingress_id_file`, lock already held (`lock_path`), or RADOS
  connect failure. Check stderr and confirm no duplicate ingress holds the lock.
- **Exit `2`:** corrupt `tiering.mode` at startup (inspect/fix via the [admin procedure](deployment.md#4-mode-switch-day_seconds)), or
  incomplete drain during shutdown (check `shutdown_dropped_delta`).
- **`parked_workers > 0` (`ready_state == 0`):** inspect `worker parked:` line in stderr for
  `phase` and `cause`. Common causes are corrupt bucket control (`control_validate`) or revoked
  CephX caps (`EACCES`). Fix the cause and restart ingress.
- **`schedule_missing`:** failed scheduling phase. Fix permissions and restart if unready, even
  without parking. [Reconcile](../design/architecture.md#consistency) can restore unconsumed work.
  For missed evaluations inspect and run `eval` when due after lease expiry.
- **`worker_queue_drop` / `active_limit_drop` / `dropped_delta_handoff` increasing:** ingress or
  RADOS cannot keep up. Increase `worker_shard_cnt`, `event_queue_capacity`, or `active_max_keys`,
  and check OSD latency.
- **`invalid_truncated_packets`:** check framing, truncation and both identity limits.

#### Lost counts on slow storage

Each worker flushes one batch while `flush_queue_capacity` more (default `1`) can wait. When the
queue is full, the handoff of the next batch is retried with doubling delays. When either handoff
limit is reached, the batch is dropped with everything counted into it meanwhile
(`dropped_delta_handoff`). With the defaults (`100` attempts, `60000` ms) that happens about a minute
after the first blocked handoff: the delays grow to `retry_max_ms`, so the time limit is reached first.
If `handoff_retry_exhausted` grows, first find out why flushes are slow (`last_flush_duration_ms` shows
the last successful one) or whether a flush worker is parked after a failure. Then raise
`handoff_max_elapsed_ms`, and `handoff_max_attempts` when it is the limit that is reached: a
configuration that still sets the Go values (`5` and `10000`) gives up after about 1.5 seconds, and more
time alone does not help it. See [ADR 0009](../adr/0009-ingress-handoff-limits.md). The waiting batch of
each worker stays bounded by `active_max_keys` and `active_max_identity_bytes`: at these limits known
keys are still counted, and new keys that do not fit are dropped (`active_limit_drop`).

### `transitiond` errors and exit codes

- **`lookup_fallback_error` / `lookup_fallback_mismatch`:** check access, layout, reshard,
  key mismatch and decoding. `list` bypasses point lookup but still needs index access.
- **`overloaded`:** check file descriptor exhaustion before tuning queue size or load.
  Agent `outcome_OVERLOADED` counts transition replies only.
- **`INVALID_REQUEST`:** check framing, placement, target validity and allowlists.
- **`UNSUPPORTED`:** expected for non-current null versions, objects without a real ID tag, or
  `cloud-s3` tiers.
- **`STALE`:** check for concurrent changes. Agent normally defers.
- **`UNKNOWN`:** verify actual object and pending work before retrying.
- **Exit 1** includes lock, SAL or listener failure. **Exit 2** includes usage and config.
- **Exit 3** can also come from the watchdog after `shutdown_grace_ms + 10s` during cleanup,
  without emitting `shutdown_forced`. Restart, check outstanding copies, and inspect pending leases
  and hints as above.

### Sender return codes (`record_access`)

The Lua adapter swallows errors to keep S3 failing open. When testing `record_access` directly:

- `skipped`: placement mismatch, non-tracked operation/status, or missing identity fields.
- `invalid_socket_path` / `socket_path_too_long`: fix `socket_path` (absolute, no NUL, `< 108` bytes).
- `encode_error`: invalid identity (check `errno` against `enum wire_status` in `sender/access_wire.h`).
- `socket_error` / `send_error`: ingress is down, socket missing/unwritable, or datagram queue full.
