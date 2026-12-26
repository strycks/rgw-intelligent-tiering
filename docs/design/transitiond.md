# Transition daemon (`rgw-tier-transitiond`)

`rgw-tier-transitiond` executes object discovery and storage-class transitions inside Ceph's RGW
storage abstraction layer (SAL). It is the only process in the system that links RGW internals.
Separating it from the agent keeps Ceph-version-specific code in one small binary and prevents a
crash inside RGW code from taking the agent down.

## Request flow

A Unix stream connection serves at most one request (see [protocol](../protocol.md)).

```mermaid
flowchart LR
    client[Agent or CLI] -- "RGWT request" --> acceptor["Acceptor thread<br/>(main.cc)"]
    acceptor -- "conn_queue (bounded)" --> worker["Worker pool<br/>(worker_threads)"]
    worker -- "DISCOVER" --> discover["execute_discover<br/>(discover.cc)"]
    worker -- "TRANSITION" --> guard["InflightSet<br/>(inflight.cc)"]
    guard --> trans["execute_transition<br/>(transition.cc)"]
    discover --> lookup["find_entry / lookup_head<br/>(sal_index.cc, sal_head.cc)"]
    trans --> lookup
    trans --> sal["hl.obj->transition()<br/>(RGW SAL)"]
    sal --> classify["classify_native_result<br/>(classify.cc)"]
    worker -- "response, then JSON log" --> sink["LogSink writer<br/>(log_sink.cc)"]
```

1. **Accept and decode (`transitiond/daemon/main.cc`).** The acceptor calls `accept4` and pushes
   the descriptor into `conn_queue` (`BoundedQueue<int>`, capacity `accept_queue_capacity`). If the
   queue is full, it attempts one nonblocking `OVERLOADED` (`-EBUSY`) reply.
2. **Deadlines.** When a worker dequeues a connection, it starts one `request_read_timeout_ms`
   deadline covering both the 12-byte header and the payload. Before replying, it starts a separate
   `response_write_timeout_ms` deadline for writing the response frame.
3. **Authorization and order.** Restrict socket access. `DISCOVER` validates the key and loads
   the bucket without checking placement. `TRANSITION` validates the key and target allowlist,
   acquires the identity guard (`BUSY` on contention), checks shutdown, then loads the bucket.
   Missing buckets give `NOT_FOUND` (`-2002`). Only transitions check `allowed_placement_ids`,
   `valid_placement()` and the `cloud-s3` exclusion.
4. **Index lookup (`sal_index.cc`, `index_lookup.cc`).** With `index_lookup = "point"` (default),
   `find_entry` reads the exact cls_rgw OMAP key(s) on the chosen shard using one
   `omap_get_vals_by_keys` call (only for `Normal` bucket index layouts). Only a clean existing
   entry (`point`) or clean delete marker (`point_not_found`) is returned directly; absent keys,
   pending operations, decode/key mismatches, and read errors fall back once to ordered listing
   (`find_exact_entry`). With `index_lookup = "list"`, listing runs directly. A listing I/O
   `-ENOENT` (for example, a shard removed by a reshard after `load_bucket`) is normalized to
   `-EAGAIN` (`RETRYABLE`), never `NOT_FOUND`.
5. **Pre-check (`transition.cc`).** Reject cloud-tiered entries and stale expected mtime before
   head lookup. `DISCOVER` skips these transition checks.
6. **Head (`sal_head.cc`).** Skip the head for a non-current null version. Otherwise read with
   `set_atomic(true)`. On a miss, list again once. Absence gives `NOT_FOUND`, listing errors
   propagate, and a surviving entry gives `UNKNOWN` unless now a non-current null version.
   `DISCOVER` reports non-current nulls and mismatched head/index mtimes without a verified tag.
   `TRANSITION` rejects non-current nulls, then checks mtime agreement (`STALE`). Matching target
   classes give `ALREADY_IN_TARGET` even without a tag. Class disagreement gives `UNKNOWN`.
   A copy requires a nonempty, non-fake ID tag.
7. **Native transition and classification (`classify.cc`).** `hl.obj->transition()` runs without
   a socket deadline. Afterwards, `classify_native_result` uses the return code `r` and pre-call tag status without
   re-reading index or head:
   - `r == 0` with real ID tag: `COMPLETED` (`rc_ok`); without real ID tag: `UNKNOWN`
     (`rc_ok_unfenced`).
   - `r == -ECANCELED`: `STALE` (`rc_canceled`).
   - `r == -ENOENT`: `UNKNOWN` (`rc_enoent`, because the entry existed at pre-check).
   - `r < 0` and retryable (`-EAGAIN`, `-EBUSY`, `-ETIMEDOUT`, `-EINTR`, `-ENOTCONN`,
     `-ECONNREFUSED`, `-ESHUTDOWN`, `-2300`): `RETRYABLE` (`rc_retryable`).
   - `r == -ENOTSUP` or `-EOPNOTSUPP`: `UNSUPPORTED` (`rc_error`).
   - Anything else, including `r > 0`: `INTERNAL_ERROR` (`rc_error`).
8. **Response before logging.** The worker attempts the reply before queuing the
   JSON `transition` or optional `discover` line. It does not wait for stdout to deliver the
   log record.

## Threads, queues, and shutdown

- **Signal thread (main).** `block_shutdown_signals()` masks `SIGHUP`, `SIGINT`, and `SIGTERM`
  before Ceph initialization or thread creation (`signals.cc`). The main thread waits in
  `sigwait()`, ignores `SIGHUP`, and handles `SIGINT`/`SIGTERM`.
- **Acceptor thread.** One `std::jthread` polling the listening socket and an `eventfd` wakeup
  descriptor. Feeds `conn_queue` (bounded by `accept_queue_capacity`).
- **Worker threads.** `worker_threads` `std::jthread`s pop connections from `conn_queue`. The
  same pool handles both `DISCOVER` and `TRANSITION`.
- **Metrics thread.** Attempts one `metrics` JSON line every `metrics_interval_ms` and once at clean
  shutdown.
- **Log writer thread (`log_sink.cc`, `log_sink.h`).** Drains a pre-allocated ring buffer of
  `4096` slots (`kMaxRecordBytes = 64 KiB`). `try_emit()` allocates and locks briefly but never
  waits for stdout or queue space. Rejections increment `log_records_dropped`.
- **SAL runtime (`sal_driver.cc`).** `init_sal()` forces `rgw_cache_enabled=false` and fails
  startup if the override does not take effect. It also requires Ceph `>= 21.2.1`.
  `compute_zonegroup_lc_plain()` omits `FLAG_LOG_OP` when all zones use `rgw`, `archive`, or empty
  tier type; otherwise it passes `FLAG_LOG_OP`.
- **Shutdown watchdog.** On `SIGTERM`/`SIGINT`, a watchdog thread calls `_Exit(3)` after
  `shutdown_grace_ms + 10s` if shutdown stalls. After stopping acceptance and unlinking the
  socket, the daemon attempts `SHUTTING_DOWN` replies on queued connections. If any worker has
  not exited within the grace period, it attempts to log `shutdown_forced` and exits with code 3
  without closing SAL. The watchdog can exit without that event.

## Crash and failure behavior

- **Before the native call.** This request has made no copy. Pending state belongs to the agent.
- **During or after the call.** A disconnect does not cancel copying. Publication may succeed
  without a reply. Revalidate with `DISCOVER` before retrying. See [agent recovery](agent.md#crash-behavior-at-each-step).
- **Restart while clients retry.** The `InflightSet` lock is process-local. A second daemon
  instance cannot prevent duplicate copy I/O, though Ceph's ID-tag fence still prevents stale
  publication on unversioned objects.

## Design choices and alternatives rejected

- **Separate process instead of linking RGW into the agent.** RGW internal headers change across
  Ceph releases. Isolating them confines rebuilds and crashes to `transitiond`.
- **Bypass RGW cache (`rgw_cache_enabled=false`).** Stale cached bucket info or object state
  would undermine pre-checks.
- **No post-call re-read after `transition()`.** Classification trusts the native return code
  (requiring Ceph 21.2.1+ ID-tag cancellation) rather than paying extra RADOS reads that still
  could not distinguish every concurrent overwrite.
- **Point lookup with ordered-list fallback.** Avoids listing hot shards on the common
  path while keeping `list` as a kill switch (`index_lookup = "list"`).
- **Direct `_Exit(3)` on forced shutdown.** Closing Ceph storage while worker threads are blocked
  in SAL causes use-after-free crashes and hangs.

## Known limits

- **Ceph version-ID fencing defect (v20.2.1 and v21.x through v21.2.2).** Ceph skips the final
  ID-tag comparison when transitioning objects that have a version ID
  ([issue 83294](https://tracker.ceph.com/issues/83294),
  [fix PR 74033](https://github.com/ceph/ceph/pull/74033)). If such a version is deleted or its
  tags change during the transition, the deleted version can reappear or the tag update can be
  lost while `transitiond` reports `COMPLETED`. RGW's own lifecycle transitions use the same code.
  Objects without a version ID are not affected. This project runs Ceph unmodified, so the defect
  remains until a Ceph release includes the fix.
- **Shared workers.** Allow headroom for discovery across all clients and outstanding copies,
  including calls whose clients timed out. No workers are reserved for discovery.
- **No mid-flight cancellation.** An in-progress `hl.obj->transition()` cannot be aborted.
- **No cross-daemon in-flight lock.** Two daemons targeting the same object can copy tails twice.
- **Internal cls_rgw OMAP encoding.** Point lookup encodes internal `cls_rgw` key prefixes
  (`\x80` + `"1000_"`, `"\0i"`, `"\0d"`) and must be re-validated on every Ceph upgrade.
- **Stderr blocking.** Ceph logs go to stderr; a stalled stderr reader can block the daemon.
  Stdout JSON logs are best-effort and drop when `LogSink` fills.
- **Fallback cost.** Ordered listing can require several pages.
