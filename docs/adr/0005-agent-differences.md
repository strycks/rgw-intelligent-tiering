# 0005. Agent differences from Go

Status: accepted

## Pending leases at capacity

Go removes expired leases when the cache is full, then skips every put if no space remains.
This can leave a key deferred past a shorter lease that the worker just wrote.

After removing expired leases, C++ accepts updates to existing keys even when the cache
remains full. It still rejects new keys until space is available. The cache stays bounded
and a shortened lease takes effect immediately.
