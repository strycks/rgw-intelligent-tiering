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
