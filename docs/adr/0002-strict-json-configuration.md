# 0002. Stricter JSON configuration than Go

Status: accepted

## Context

The Go services read their configuration with `encoding/json`. It matches field names without regard
to case, lets the last of two equal keys win, and replaces invalid UTF-8. The Go ingress also takes
`null` as "keep the default", while the agent and the simulator reject it.

## Decision

All C++ components read configuration through `strict_json.h`. Field names, types, defaults and
limits stay the same, and unknown fields and trailing data are still errors. In addition, these are
errors everywhere: a field name in the wrong case, a duplicate key, `null`, and invalid UTF-8.
The `rgw-tier-transition-ramp` JSON Lines input likewise requires the exact field names
`bucket`, `bucket_id`, `tenant`, `object`, `version_id`, and `target`, and rejects non-object
lines (such as `null`) and invalid UTF-8; numbers on the command line have no digit separators.
In the cost model, duplicate transition detection keys on `(from, to)` pairs instead of `from + "->" + to` strings, so tier names containing `"->"` are not conflated.

**Reason:** Each of these is a mistake in the file, and Go hides it. One reader for all components
also means one set of rules. A file that follows the documented format works with both versions.
