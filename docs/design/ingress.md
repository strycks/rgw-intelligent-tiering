# Access ingress (`rgw-tiering-ingress`)

`rgw-tiering-ingress` decouples RGW request handling from RADOS writes. It accepts non-blocking
`RGWA` v1 datagrams from the [sender](sender.md) over a local Unix datagram socket, aggregates
per-object access counts in memory, and flushes cumulative totals plus schedule hints to RADOS
OMAP. It links only public `librados`.

## Path of one access event

```mermaid
flowchart LR
    sock["Unix datagram socket<br/>(socket.cc)"] --> recv["Receiver thread<br/>(receiver.cc)"]
    recv -- "worker_hash % W<br/>events queue" --> cw["Counter worker i<br/>(counter_worker.cc)"]
    cw -- "frozen DeltaBatch<br/>flush_queue" --> fw["Flush worker i<br/>(flush_worker.cc)"]
    fw --> ctrl["ControlCache<br/>(control_cache.cc)"]
    fw --> cw2["ChunkWriter<br/>(chunk_writer.cc)"]
    cw2 -- "CAS counter, then insert hint" --> rados[("RADOS OMAP")]
```

1. **Receive and decode (`ingress/src/receiver.cc`, `socket.cc`).** The receiver thread polls the
   non-blocking `AF_UNIX` `SOCK_DGRAM` socket (`kRecvBufferSize = 4108 + 256` bytes) and an
   `eventfd` wakeup descriptor. `msg_control` is omitted so `SCM_RIGHTS` descriptors are never
   accepted. Truncated or invalid datagrams increment `invalid_truncated_packets` and are dropped.
   Valid events are decoded by `decode_access_event()` (`core/src/access_event.cc`).
2. **Route to worker (`core/src/rados_names.cc`).** The receiver builds the storage key `K`
   (`object_name`, or `object_name || 0xFF || version_id`), computes
   `worker_hash = djb32(tenant + "." + bucket_instance + "." + K)`, and calls `try_push()` on
   `workers_[worker_hash % worker_shard_cnt]->events`. If the queue is full, the event is dropped
   (`worker_queue_drop`).
3. **Aggregate (`counter_worker.cc`).** Each counter worker owns a private `DeltaBatch` map
   (`active`). It increments existing keys (dropping and counting `delta_overflow_drop` at
   `INT64_MAX`) or inserts new keys while within `active_max_keys` and `active_max_identity_bytes`.
   At a limit or flush tick it tries to move the map into `flush_queue`. During backoff the map
   remains active and can accept increments. Exhausting the handoff budget discards the batch
   (`dropped_delta_handoff`).
4. **Resolve bucket control (`control_cache.cc`).** The flush worker resolves every bucket in the
   batch through the process-wide `ControlCache`. On a cache miss, one leader thread per bucket
   executes RADOS I/O while followers wait on the leader's condition variable within their own
   retry budgets:
   - Read `T.B` from the control pool.
   - If missing (`ENOENT`), create it atomically with `CREATE_EXCLUSIVE` (`shard_version = 0`,
     `num_shards = 65536`, `target_num_shards = 65536`, `reshard_status = "ACTIVE"`). On
     `EEXIST`, read the winning record back.
   - If `bucket_name` differs from the request's authoritative name, repair it with
     `assert_exists` + `omap_set` on `bucket_name` only.
   - `RESHARDING`, `DELETED`, and `PURGED` buckets are cached and their deltas are dropped
     (`dropped_deltas_blocked_bucket` / `dropped_deltas_deleted_bucket`). Corrupt records are
     cached as permanent errors and park the worker.
5. **Group and chunk (`flusher.cc`).** Ready entries are grouped by counter OID `T.B.V.I.S`
   (`S = djb32(K) % num_shards`) and split by `batch_max_keys` and `batch_max_bytes` (estimating
   each entry as `key.size() + 52` bytes; see [limits](../configuration.md#ingress)).
6. **Read, prepare, CAS, schedule (`chunk_writer.cc`).** For each chunk:
   - **Read.** Fetch existing counter bytes via `counter_store_.read()` with retry budget
     `counter_read_max_attempts` / `counter_read_max_elapsed_ms`.
   - **Ghost-commit check.** After a conflict, if any key already equals the value prepared in the
     previous round, the earlier write landed after all; record `ghost_commits`, commit the chunk,
     and move straight to scheduling without adding the delta twice.
   - **Prepare.** Invalid/malformed existing counter bytes reset the baseline to `0` (counting
     `invalid_counter_resets`) while still comparing against the exact raw bytes read. Keys whose
     sum would exceed `INT64_MAX` are dropped and erased from `batch` so later rounds do not
     double-count them (`invalid_counter_delta_dropped`).
   - **Compare-and-swap.** Write with `CREATE` (non-exclusive) + `omap_cmp` + `omap_set`. On
     conflict, re-read and repeat up to `counter_cas_conflict_max_attempts`. On unknown outcome,
     read back: any key equal to its prepared value counts as applied; all keys still equal to
     expected counts as `set_unknown_not_applied` (retry same write); anything else counts as
     `set_unknown_conflict` (re-read and re-prepare).
   - **Schedule.** Compute `day = day_index(now, day_seconds)` and insert `K -> "1"` into
     `D.T.B.V.S` under the schedule budget. A failed attempt increments `schedule_errors`.
     `schedule_missing` counts abandoned scheduling, including cancellation.

## Threads, queues, and shutdown

- `cmd/rgw-tiering-ingress/main.cc` blocks `SIGINT`/`SIGTERM` before connecting to RADOS or
  starting threads. A temporary `startup` thread preserves default signal termination while
  `librados` connects.
- `Manager::start()` (`manager.cc`) holds `ProcessLock` (`flock` on `lock_path`), binds the
  socket with mode `0666`, creates `eventfd`, and starts: `worker_shard_cnt` flush workers,
  `worker_shard_cnt` counter workers, and `1` receiver thread.
- Bounded queues per worker: `events` (`event_queue_capacity`) and `flush_queue`
  (`flush_queue_capacity`).
- Graceful shutdown (`SIGINT`/`SIGTERM`): unlink socket path, wake receiver, wait for receiver to
  exit (so queued datagrams are not dispatched during close), close `events` queues so counter
  workers flush active batches, wait up to `shutdown_grace_ms` for workers. If workers do not
  join after cancellation and post-cancel grace, `main` calls `_Exit(1)` without closing live
  RADOS handles.
- Exit codes: `0` clean shutdown, `1` fatal startup/config/lock error or unjoined workers, `2`
  corrupt `tiering.mode` at startup or incomplete drain on shutdown.

## Crash and failure behavior

- **Crash before counter CAS.** Buffered deltas in memory are lost. S3 requests are unaffected.
- **Socket access.** Restrict directory traversal because the socket mode is `0666`.
- **Unread datagrams at shutdown.** `run_receiver_loop()` stops immediately when `stop` is set
  without draining unread packets left in the kernel socket receive buffer.
- **Worker parking (`flush_worker.cc`).** A permanent or unresolved control or counter error sets
  `ready_state = 0`, increments `parked_workers`, logs `worker parked`, and halts only that flush
  worker until restart so the remaining workers keep serving traffic.

## Design choices and alternatives rejected

- **Totals per ingress ID instead of shared deltas.** Each ingress owns its own counter OID
  `T.B.V.I.S`, so no two ingresses contend on the same counter key and the agent can re-read
  totals safely.
- **No online control-cache eviction.** Keeping bucket control immutable avoids hot-path RADOS
  reads and matches the single-purpose lifecycle; only bucket name repair writes back.
- **Prepared chunk immutability.** On transient or unknown write failure, the writer never
  re-reads and re-adds deltas before resolving the prepared write, avoiding double-counting.
- **Separate counter and flush threads per shard.** Slow RADOS retries block only the flush
  thread; the counter thread keeps aggregating up to its batch cap and handoff timeout.
- **Process lock.** Before connecting, `main` takes `flock` on the configured file. Different
  lock files do not protect against duplicate ingress IDs.

## Known limits

- **Control cache never invalidates online.** A bucket deleted or resharded after caching keeps
  its old `ACTIVE` entry in memory until ingress restarts, so an active batch can recreate a
  counter after purge.
- **No live mode reload.** `day_seconds` is read once from `tiering.mode` at startup.
- **No backpressure to RGW.** Full socket buffers, full `events` queues, full `active` maps, and
  exhausted handoff budgets all drop events rather than blocking S3 requests.
- **Parked worker requires restart.** A parked flush worker stays parked until the process stops.
- **Single-line metrics only on stdout.** Summaries are written every 10 seconds to stdout (not
  configurable). A forced exit skips the final one.
