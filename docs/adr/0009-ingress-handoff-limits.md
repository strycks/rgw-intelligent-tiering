# 0009. Longer ingress handoff limits than Go

Status: accepted

## Context

A counter worker hands its batch to the flush worker through a bounded queue. When the queue is full
it retries with doubling delays, and drops the batch when a limit is reached. Go allows 5 attempts and
10 seconds. The five attempts are normally used up after about 1.5 seconds, long before the 10 seconds.

In a benchmark rehearsal 4,772 of 15,433 access counts were lost this way. The flushes were slow
because of the test machine: a slow hard disk and resource stress, with the Ceph cluster, all services
and the load generator on one small virtual machine. One flush took up to 11.9 seconds. Counting itself
was correct, and the lost counts were reported in `dropped_delta_handoff`. With 100 attempts and
60 seconds, two later runs on the same machine lost none (7,955 and 16,615 events).

## Decision

The defaults are `handoff_max_attempts` 100 and `handoff_max_elapsed_ms` 60000. Delays still double
from `retry_base_ms` up to `retry_max_ms`, so the time limit is reached first, typically after 18 or 19 attempts.

## Consequences

- During a stall a batch waits up to about a minute for the flush worker, instead of being dropped after
  1.5 seconds. On storage that keeps up nothing changes.
- The waiting batch stays bounded by `active_max_keys` and `active_max_identity_bytes` for each worker.
  At these limits known keys are still counted, but new keys that do not fit are dropped
  (`active_limit_drop`), so a stall with many different keys can still lose counts.
- On shutdown a waiting batch can use more of the drain time. The drain is still bounded by
  `shutdown_grace_ms`.
- A configuration file that sets the Go values keeps the Go behavior.
