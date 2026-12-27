# 0005. Agent differences from Go

Status: accepted

## Pending leases at capacity

Go removes expired leases when the cache is full, then skips every put if no space remains.
This can leave a key deferred past a shorter lease that the worker just wrote.

After removing expired leases, C++ accepts updates to existing keys even when the cache
remains full. It still rejects new keys until space is available. The cache stays bounded
and a shortened lease takes effect immediately.

## RPC cancellation during shutdown

Go counts a canceled RPC as a breaker failure and records an unknown outcome for a canceled
transition. In C++, when the client returns `kCancelled` on stop, the worker records neither a
breaker result nor a transition outcome metric. A local shutdown gives no evidence about
daemon health. The worker keeps the pending lease for a canceled transition.

## Holdoff while dispatching a page

Go reads the clock once per page of keys and compares every key's holdoff with that time. C++ reads
it for each key. If dispatching waits, for example for the breaker, a holdoff that ends meanwhile
lets the key through in the same pass instead of the next one.

## Inspection errors

Go formats the error in `inspect_error` with `%q`. Its Go string escapes can make the
line invalid JSON. C++ quotes the error as a JSON string so log readers can parse every line.

Error text can differ from Go for syntax errors inside malformed JSON, for control characters
and invalid UTF-8 in quoted values, and for the formatting of very large or small numbers.
The exit code, output stream and error step stay the same.

## Stop during a listing or first-page read

Go counts all listing failures (including cancellation), skips counting/logging context errors on
first-page reads, and can select cancellation before consuming a reader result in `Tick`. In C++,
`list_due` and `process_first_page` check `stop.stop_requested()` before inspecting the store
result, and `list_due` skips `list_error` and the diagnostic log for `kCancelled`. A non-context
backend failure delivered while stopping is therefore not counted or logged. No scheduled work is
lost: a mid-scan tick error keeps unprocessed OIDs in the due list, and a relist failure clears it
so the next tick relists persistent schedule objects.

## Empty schedule object with version 0

Both implementations require an empty final page and a successful current closed-day check
covering the object; an open day or failed check keeps the OID even at version 0. For eligible
objects with version 0 (disappeared between listing and reading), Go passes 0 to the reaper or
`remove_object_if_version`. C++ counts it as removed and drops it from the cache immediately
without sending a removal request (`remove_object_if_version` rejects version 0).

## Pre-send stop check for RPCs

Go calls the transition client with the canceled context. In C++, `discover` and `retry` check
`stop.stop_requested()` before sending an RPC. On shutdown, C++ can skip discovery without
incrementing `discover_rpc_calls` or setting `drop_detail`, and can skip the first transition
attempt after claiming `PENDING`. The local shutdown does not count as a breaker failure, and the
pending lease remains for recovery.

## Answer that is waiting when a send fails

A full daemon answers `OVERLOADED` and closes the connection without reading the request. If it
closes before the agent has sent everything, the send fails with `EPIPE` or `ECONNRESET`. Go
reports that error without reading. C++ first reads the answer and uses it if it is valid;
otherwise it reports the send error as Go does.

For a transition, Go therefore records `UNKNOWN`, does not retry, and holds the object until its
lease ends (`lease_ms`). C++ records `OVERLOADED` and retries within the attempt and lease
limits. If the last answer is still a refusal, it shortens the lease to
`transition_requeue_delay_ms` from now, unless the lease ends earlier. A discovery is dropped in
both versions; C++ names the real reason.
