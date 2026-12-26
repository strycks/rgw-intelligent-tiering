# 0004. Ingress accounting differs from Go in two rare cases

Status: accepted

## Context

Ingress adds counts with a compare-and-swap and reports every accepted event in exactly one metric.
Go breaks this rule in one case, and in another it does more work than needed.

## Decision

- **Overflow followed by a conflict:** a key whose total would overflow is dropped and counted once.
  After a conflict, C++ sums only the keys that are left. Go keeps the first sum, so a failed reread
  counts the dropped key again.
- **Unknown write on an existing empty counter:** when the value is still empty afterwards, the write
  did not land. C++ records `set_unknown_not_applied` and repeats the same write. Go records
  `set_unknown_conflict` and reads again first.

## Consequences

Stored counters and schedule entries are the same in both versions. Only these metrics differ.
