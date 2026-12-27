# Architecture

The system moves each RGW object to the storage class that fits how often it is read. It learns
access from RGW itself, keeps all its state in RADOS, and moves data only through RGW's own
transition code.

```mermaid
flowchart TD
    client[S3 client] --> rgw[RGW]
    rgw -- "Lua hook + C sender<br/>Unix datagram" --> ingress
    ingress -- "access counts, schedule" --> omap[("RADOS OMAP<br/>counters, schedule, state, control")]
    agent <-- "read, compare-and-swap" --> omap
    agent -- "Unix socket request" --> transitiond
    transitiond -- "SAL Object::transition" --> data[("RGW data pools")]
    rgw --> data
```

## Components

| Component | Job | Ceph dependency |
|---|---|---|
| `sender` | Lua script and C module inside RGW. Sends one datagram per successful access | RGW's Lua API |
| `ingress` | Adds up accesses in memory and flushes totals and schedule entries to RADOS | public `librados` |
| `agent` | Finds due objects, updates scores, picks a tier, requests transitions, repairs lost work | public `librados` |
| `transitiond` | Runs one transition per request with RGW's code, and reports what happened | RGW internals |
| `core` | Types, codecs, scoring, policy, and the interfaces between the parts above | none |
| `algo` | [Simulates policies offline](simulator.md) with the same scoring and policy code as the agent | none |

`transitiond` is a separate process because RGW's internal API changes with every Ceph release. Only
this small program has to be rebuilt for a new version, and a crash in it cannot take the agent down.

## Data in RADOS

`T` is the tenant, `B` the bucket instance, `V` the shard version, `S` the shard, `I` the ingress ID
and `D` the day. `K` is the object name, plus `0xFF` and the version ID for a specific version.

| Pool | Object name | Key → value |
|---|---|---|
| control | `T.B` | bucket name, shard layout and bucket status |
| counters | `T.B.V.I.S` | `K` → total accesses ever, as decimal text |
| schedule | `D.T.B.V.S` | `K` → `1`: evaluate this object once day `D` is closed |
| state | `T.B.V.S` | `K` → score, last and next evaluation day, generation, deleted tombstone flag, running transition |

- Counters are totals, not deltas, and each ingress writes only its own. The agent subtracts the
  total it saw last, so reading a counter twice does no harm.
- The day is the first part of a schedule name. The agent finds due work from object names alone and
  never scans every S3 object.
- Everything sits in dedicated pools, never in S3 metadata or RGW's own objects.

## Life of an access

1. RGW finishes a request, and the sender emits a datagram without blocking. If ingress is down, the
   event is lost and the S3 request is not affected.
2. Ingress adds the event to an in-memory total. On each flush it raises the counter with a
   compare-and-swap (CAS), then attempts to insert a schedule entry for the current day.
3. A day closes after a configured grace period (`close_grace_ms`) so late flushes still count,
   though cumulative counters can already include newer open-day accesses. The agent reads the
   schedule entry, state, and counters, updates the score, and picks a tier (see
   [scoring](scoring.md) for how evaluation time and hint selection affect the result).
4. If the object is already in that tier, the agent stores the updated state with the next
   evaluation day. Otherwise it claims a timed transition lease in state before calling
   `transitiond`, and commits or leaves the lease pending based on the
   [result](agent.md#path-of-one-object).

## Consistency

State and schedule live in separate RADOS objects, and no transaction covers both. For scheduled
work the agent publishes a decision in three steps:

1. CAS the state from generation `G` to `G+1`.
2. Insert the next schedule entry.
3. Remove the old schedule entry, unless its day is still open and ingress may add to it.

A crash after step 1 or step 2 leaves the old hint behind so a later pass can retry safely. Manual
`eval` has no source hint to fall back on. When two agents race on the same object, only one wins
the CAS; the loser reads the winning state and stops (ensuring the winner's next hint exists when
the winner is finished and eligible). A write that times out reports an unknown outcome rather than
a plain failure, so the caller reads the value back before continuing. See
[crash cases](agent.md#crash-behavior-at-each-step).

For active buckets, reconcile scans current-layout counters for configured ingress IDs.
For a positive total it inserts today’s hint if state is absent or the total exceeds `last_cnt`. It does
not audit schedules. It misses state without counters and can miss a lost decay, GC
or pending lease hint when counts have already been consumed. Inspect the object and
run [`eval`](../operations/runbook.md) when due, after any lease expires.

An overwrite can race a move. ETag and mtime cannot replace RGW's ID tag, because two different
uploads can share the same ETag and mtime. Check [fence limitations](transitiond.md#known-limits)
before enabling transitions.

## Interfaces

Components meet only at the interfaces in `core/include/tiering/`:

| Header | Purpose |
|---|---|
| `error.h` | `Result<T>`, and error kinds that say what the caller can do next |
| `clock.h` | Wall clock, steady clock and sleep |
| `store.h` | One interface per pool, used by both ingress and agent |
| `transition.h` | Requests to `transitiond` |
| `strict_json.h` | Configuration files, where every mistake is an error |

A store instance belongs to one thread. `main` opens one set per worker from a single cluster
connection and passes the instances down, so no component knows how a store is made.

Tests replace stores, clock and client with fakes, so races, crashes and timeouts can be produced
on purpose and without a cluster.
