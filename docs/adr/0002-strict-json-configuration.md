# 0002. Stricter JSON configuration than Go

Status: accepted

## Context

The Go services read their configuration with `encoding/json`. It matches field names without regard
to case, lets the last of two equal keys win, and replaces invalid UTF-8. The Go ingress also takes
`null` as "keep the default", while the agent and the simulator reject it.

## Decision

All C++ components reject a field name in the wrong case, a duplicate key, `null`, unknown fields,
and trailing data. Field names, types, defaults, and limits stay the same as Go.

- `agent`, `ingress`, and `algo` read configuration through `core/include/tiering/strict_json.h`,
  which also rejects invalid UTF-8.
- `transitiond` reads flat JSON through its own parser (`transitiond/daemon/config_json.h`),
  because it stays decoupled from `core`'s JSON dependency; it also rejects `\u` escapes, floats,
  negative numbers, nested objects, non-string arrays, trailing commas, leading zeros, unescaped
  control bytes, and files larger than 64 KiB. (It copies bytes `>= 0x20` verbatim rather than
  running a UTF-8 validator.)

The `rgw-tier-transition-ramp` JSON Lines input likewise requires the exact field names
`bucket`, `bucket_id`, `tenant`, `object`, `version_id`, and `target`, and rejects non-object
lines (such as `null`) and invalid UTF-8; numbers on the command line have no digit separators.
In the cost model, duplicate transition detection keys on `(from, to)` pairs instead of `from + "->" + to` strings, so tier names containing `"->"` are not conflated.

**Reason:** Each of these is a mistake in the file, and Go hides it. A file that follows the
documented format works with both versions.
