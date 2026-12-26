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
| `algo` | Simulates policies offline with the same scoring and policy code as the agent | none |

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
| state | `T.B.V.S` | `K` → score, last and next evaluation day, generation, running transition |

- Counters are totals, not deltas, and each ingress writes only its own. The agent subtracts the
  total it saw last, so reading a counter twice does no harm.
- The day is the first part of a schedule name. The agent finds due work from object names alone and
  never scans every S3 object.
- Everything sits in dedicated pools, never in S3 metadata or RGW's own objects.

## Life of an access

1. RGW finishes a request, and the sender emits a datagram without blocking. If ingress is down, the
   event is lost and the request is not affected.
2. Ingress adds the event to an in-memory total. On each flush it raises the counter with a
   compare-and-swap, then inserts a schedule entry for the current day.
3. A day closes some time after it ends, so that late flushes still count. The agent then reads
   the schedule entry, the state and the counters. It updates the score `S = alpha * new_accesses + (1 - alpha)^days * S_previous` and picks a tier from it.
4. If the object is already in that tier, the agent stores the new state with the next evaluation
   day, which is the day the score would fall below the tier's threshold.
5. Otherwise the agent marks the state as pending, with a lease, and asks `transitiond` to move the
   object. After the reply it stores the final state.

## Consistency

**State and schedule are separate RADOS objects, and no transaction covers both.** The agent
always works in this order:

1. compare-and-swap the state from generation G to G+1;
2. insert the next schedule entry;
3. remove the old schedule entry, unless its day is still open and ingress may add to it.

A crash after step 1 leaves a state without its next entry, and a crash after step 2 leaves an extra
old one. The old entry is still there in both cases, so the work is repeated. Repeating is safe,
because the state then shows what was already done. The reconciler scans counters and state for
objects whose entry is missing for any other reason, and adds it again.

**Two agents may pick the same object.** Only one of them wins the compare-and-swap. The other reads
the state again, makes sure the winner's next schedule entry exists, and stops.

**A write can time out and still be applied.** Such a write reports an unknown outcome, never a
plain failure, and the caller reads the value back before it continues.

**An object can be overwritten during its transition.** `transitiond` takes RGW's internal ID tag at
the start, and RGW checks it in the final index and head update. If a new upload changed the tag,
RGW discards the moved copy and the result is `STALE`. ETag and mtime cannot replace this check,
because two different uploads can have the same values. This needs Ceph 21.2.1 or later; earlier
versions report success when the final write loses the race. Current releases also skip the check
for objects with a version ID; see the
[known issue](../../transitiond/README.md#known-issue-in-ceph).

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
