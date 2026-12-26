# Tiering agent (`rgw-tiering-agent`)

The agent schedules object evaluations, sums access counters across all configured ingress IDs,
updates EWMA scores, asks [`transitiond`](transitiond.md) to move objects, collects tombstones,
and schedules unconsumed counts or purges deleted buckets through `reconcile`. It links only public
`librados`.

## Subcommands

`agent/cmd/rgw-tiering-agent/main.cc` dispatches six subcommands:

- `run` — continuous scheduler, workers, transition lane, reaper and reporting timers.
- `once` — one scheduler pass (closed days by default; optional `--day N` and `--include-open-day`),
  printing `once_summary`.
- `eval` — synchronous single-object evaluation with `day = -1` (never runs GC or removes hints,
  can create or refresh tombstones).
- `inspect` — read-only dump of state, counter total, current/closed day, and schedule days.
- `reconcile` — paged scan to schedule unconsumed counts, plus purge of due
  deleted buckets (`--dry-run` skips writes).
- `mode get` / `mode set --day-seconds N` — reads or writes the global `tiering.mode` object.

See [exit codes and job results](../operations/runbook.md#agent-exit-codes).

## Path of one object

```mermaid
flowchart LR
    sched["Scheduler<br/>(scheduler.cc)"] -- "JobQueue (bounded)" --> worker["Worker pool<br/>(worker.cc)"]
    worker -- "no transition" --> state[("RADOS<br/>state/schedule")]
    worker -- "Claim" --> lane["TransitionLane<br/>(lane.cc)"]
    lane -- "CAS pending + RPC" --> td["transitiond"]
    td -- "reply" --> lane
    lane -- "CAS final + hint" --> state
```

1. **Schedule scan (`agent/src/scheduler.cc`, `page_readers.cc`).** `run` lists the schedule pool
   at startup, when `closed_day` advances, and every `scheduler_relist_interval_ms` if non-zero.
   Schedule OIDs (`D.T.B.V.S`, parsed by `schedule_oid.h`) are filtered by `agent_shard_count` /
   `agent_shard_index` (`S mod N == i`), sorted by `(day, raw_oid)`, and read up to `max_day`.
   First pages are prefetched with a sliding window of `scheduler_scan_concurrency` dedicated
   RADOS I/O contexts; continuation pages are read sequentially by the scheduler thread. Each key
   passes holdoff and reserves an in-flight slot before waiting for the breaker, rate limiter
   and space in `JobQueue`.
2. **Empty closed-day OID removal (`reaper.cc`).** In `run`, empty closed-day OIDs are pushed to
   the background `Reaper` queue (rate-limited by `schedule_reap_ops_per_sec`). Workers delete with
   `assert_version` + `remove` (`remove_object_if_version`), so a concurrent hint insert aborts
   removal (`schedule_reap_version_mismatch`). In `once`, removal runs inline.
3. **Evaluation (`worker.cc`, `countersum.cc`).** A worker fetches bucket control via
   `ControlCache` (invalidated locally by `mark_deleted`). Deleted or purged buckets skip
   evaluation. A cached or stored unexpired lease can defer work before parallel counter
   reads (`read_each`). Otherwise, using state and counters, the worker handles `no_data`,
   `defer_pending`, tombstone (`gc_wait` / `gc`), or same-day `k0` directly, or calls `DISCOVER`
   on `transitiond` (recording `path = "resume"` before the call when resuming an expired pending
   transition, then running `Worker::resume()` once a snapshot returns).
4. **Scoring and transition (`transition.cc`, `lane.cc`).** `score()` calls `ewma_update()` and
   `decide()` from `core` (see [scoring.md](scoring.md)). A recalc CAS-writes state with
   `generation + 1`, inserts any next hint and conditionally removes the old one. A transition
   hands the `Claim` to `TransitionLane` (bounded by `transition_lane_capacity`, serviced by
   `transition_lane_size` threads). The lane checks stop token, day change, and breaker, then:
   - CAS-writes `PENDING` with `lease_ms` and a fresh 16-hex `job_id`.
   - Calls `transitiond` up to `transition_max_attempts` times for `OVERLOADED`, `SHUTTING_DOWN`,
     `BUSY`, or `RETRYABLE` (while remaining lease covers backoff plus RPC timeout).
   - Commits the final state (`COMPLETED`/`ALREADY_IN_TARGET` -> `next_eval_day`;
     `STALE`/`UNSUPPORTED`/`INVALID_REQUEST`/`INTERNAL_ERROR` -> `today + defer_days`;
     `NOT_FOUND` -> tombstone).
   - On `OVERLOADED`, `SHUTTING_DOWN`, or `RETRYABLE` (definite refusal), shortens the pending
     lease to `now + transition_requeue_delay_ms` via CAS (never extends it). `BUSY` and `UNKNOWN`
     keep the original lease.
5. **Garbage collection (`gc.cc`).**
   - Only `DISCOVER` with `NOT_FOUND` and `-2002` calls `mark_deleted()` to CAS control to
     `DELETED` with `deleted_day = today`.
   - Other `NOT_FOUND`: `tombstone()` CAS-writes `deleted = true`, `score = 0`, `last_cnt = tot`,
     and `next_eval_day = gc_day` (FNV-1a spread across `gc_spread_days` after `gc_after_days`).
   - When `today >= next_eval_day` and `tot == last_cnt` (or `tot < last_cnt` and `DISCOVER`
     confirms `NOT_FOUND`), `collect()` issues `compare_and_delete_each` on present counters, then
     CAS-deletes the state object key, then removes the schedule entry.
6. **[Reconcile](architecture.md#consistency) (`reconcile.cc`).** Merges counter streams for
   configured IDs in the current layout with state pages to find unconsumed counts. For
   `DELETED` buckets where `today >= deleted_day + gc_after_days`, it removes all matching
   schedule, counter, and state OIDs (in that order) by exact parsed `BucketId`, then CAS-marks
   the control `PURGED`. Control objects are never deleted.

## Threads, queues, and shutdown

- A signal waiter accompanies `run` and `once`. Continuous operation uses `worker_count` workers,
  `transition_lane_size` lane threads, one scheduler, `scheduler_scan_concurrency` readers,
  `schedule_reap_workers` reapers and separate drop summary and metrics timers.
- Each worker, lane worker, page reader, and reaper holds its own `librados` store instance(s)
  opened from one shared cluster connection.
- Shutdown order: stop scheduler -> stop reaper (does not drain pending reaps) -> close `JobQueue`
  -> share `shutdown_grace_ms` between worker drain and lane close/drain -> request cancellation
  on expiry and join both -> flush final `drop_summary` -> stop metrics and emit a final snapshot.

## Crash behavior at each step

For a scheduled evaluation with a future day, see [publication order](architecture.md#consistency).

- **After final CAS, before insertion.** The old hint remains. A same-day `k0` or `gc_wait`
  repairs the next entry. A later pass may evaluate again.
- **After insertion, before removal.** Both hints survive. Repeating the insert is safe.
- **After pending CAS.** Other workers defer without inserting a hint. On a later evaluation
  after expiry, `DISCOVER` checks the stored target. The agent can finish locally if the tiers
  match, defer an obsolete target or claim again with the newly observed mtime.
- **Mid-GC.** When due, a reduced total triggers `DISCOVER`. Object `NOT_FOUND` resumes deletion
  of remaining counters before state. After state deletion a retry with no counts sees `no_data`.
- **During purge.** A failed removal leaves `DELETED` for another pass. After an ambiguous final
  control write, check whether `PURGED` already took effect.
- **Ambiguous state CAS.** Readback can show desired bytes, competing bytes or the old value
  (`cas_unknown_not_applied`), or fail itself.

## Design choices and alternatives rejected

- **Dedicated `TransitionLane`.** Workers can evaluate other keys during copies until the lane
  queue fills. Submission then blocks the submitting worker.
- **In-memory guards (`dispatch.h`, `dispatch.cc`).** Rate limiter, `transitiond` circuit breaker
  (consecutive RPC failures or `OVERLOADED`/`SHUTTING_DOWN`; local shutdown cancellation is not
  counted), and per-key drop holdoff prevent retry storms without adding RADOS writes.
- **Static schedule sharding (`agent_shard_count` / `agent_shard_index`).** Avoids duplicate work
  across agents without distributed leases; CAS still protects correctness during reconfiguration.
- **Cumulative per-ingress counters.** Double-reading never double-counts.
- **In-memory `PendingCache` (`pending_cache.h`).** Bounded at 65,536 entries; even when full,
  updates to existing keys (such as a shortened lease) are accepted after pruning expired entries.

## Known limits

- **Ceph version-ID fencing defect.** See [transitiond.md](transitiond.md#known-limits).
- **Single-process guards and caches.** `PendingCache`, `InflightSet`, `Breaker`, and `Holdoff`
  reset on restart and are not shared between agent instances.
- **Open breaker.** While the circuit breaker is open, the scheduler pauses dispatch. Jobs that
  were already dispatched drop before evaluation (including local `k0` and `no_data` paths),
  before `DISCOVER`, or before writing a pending transition lease (`claim`).
- **Retired ingress IDs.** Counters for IDs removed from `ingress_ids_file` are not deleted by
  per-object GC; only bucket purge removes them.
- **Manual `eval`.** Existing hints remain. Without a source hint, a crash may require another
  explicit evaluation.
- **Unsharded `reconcile`.** Every agent shard lists the entire schedule pool when sharding is
  enabled, whereas `reconcile` ignores shard filters and should run as one instance.
- **Mode switch requires restart.** `day_seconds` is read once at startup.
- [Delayed first evaluation](scoring.md#known-limits) can over-decay later accesses.
- **Version-ID/tenant OID assumption.** `parse_control_oid` and `parse_state_oid` assume bucket
  tenants do not contain `.` characters.
- **Bucket purge needs `reconcile`.** Deleted buckets stay in `DELETED` until `reconcile` runs.
- **Counter snapshots may include open-day accesses.** Counters are not split by day, so reads
  made on the open day can be folded into the current evaluation.
- **Per-key holdoff clock check.** Holdoff reads the clock per key rather than once per page, so
  an entry whose backoff expires during a scan is allowed through immediately.
