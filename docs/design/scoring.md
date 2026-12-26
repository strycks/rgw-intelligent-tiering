# Scoring and tier policy (`core/src/{ewma,policy}.cc`)

Both the live [`agent`](agent.md) and the offline simulator link the exact same scoring and policy
functions from `core`, compiled with `-ffp-contract=off` and using Go-matching math routines
(`core/src/go_math.cc`) so results match bit for bit.

## Discrete EWMA update (`core/src/ewma.cc`)

`ewma_update(prev, delta, k, alpha)` advances an object's access score once per evaluation:

```text
score = alpha * delta + go_pow(1 - alpha, k) * prev
```

- `prev` — previous finite score `>= 0` (`0` for a new or revived object).
- `delta` — new accesses since `last_cnt`, clamped to `max(0, tot - last_cnt)`.
- `k` — whole days elapsed since `last_eval_day` (`max(1, today - last_eval_day)`), or `1` for a
  new or revived object.
- `alpha` — finite decay/weight factor strictly in `(0, 1)`.

If `k < 1`, `delta < 0`, `alpha` is outside `(0, 1)`, `prev < 0`/non-finite, or the result is
negative/non-finite, `ewma_update` returns `ErrorKind::kInvalid` (`EINVAL` or `EDOM`).

When an object has **no live state** (absent or tombstoned) and the job comes from schedule day
`D >= 0` with `D < today - 1`, `agent/src/worker.cc` decays the fresh score back to `D`:

```text
score = score * go_pow(1 - alpha, today - 1 - D)
```

All accesses in the first snapshot receive the same decay, even if some came later.
Manual `eval` skips this extra decay.

## Policy model and validation (`core/src/policy.cc`)

See [policy configuration](../configuration.md#policy) for validation and tier ordering.

`tier_of(policy, storage_class)` treats an empty `storage_class` as `"STANDARD"` and returns `-1`
if no tier's `storage_class` or `also_matches` matches. `desired_tier(policy, score)` returns the
index of the hottest tier whose `min_score <= score`.

## Decision rules (`decide()`)

`decide(policy, score, snapshot, key, today)` checks conditions in strict order:

1. **`cur == -1` (unknown class).** Return `kRecalc` with `blocked_reason =
   "unknown_storage_class"` and `next_eval_day = today + defer_days`.
2. **`cur == want` (already in desired tier).** Return `kRecalc` with no `blocked_reason` and
   `next_eval_day = next_eval_day(policy, score, cur, today)`.
3. **Transition guards (only when `cur != want`).** Checked in order:
   - `bit_cast<int64_t>(snapshot.size) < min_object_size_bytes` -> `too_small` (matches Go's
     signed `int64` wrap for sizes `>= 2^63`).
   - `!snapshot.has_id_tag` -> `no_id_tag`.
   - `!snapshot.is_current && key` has no `0xFF` delimiter -> `null_noncurrent`.
   Any guard returns `kRecalc` with `next_eval_day = today + defer_days`.
4. **Otherwise.** Return `kTransition` targeting `policy.tiers[want].storage_class`.

## Next evaluation day (`next_eval_day()`)

Given the object's current tier `theta = policy.tiers[tier_idx].min_score`:

- If `theta == 0.0` (coldest tier), return empty (`-1` on disk). No predicted hint is needed.
- If `score < theta`: return `today + 1`.
- If `score * go_pow(1 - alpha, max_eval_horizon_days) >= theta`: return
  `today + max_eval_horizon_days`.
- Otherwise, binary search `lo = 1 .. hi = max_eval_horizon_days` for the smallest `k` such that
  `score * go_pow(1 - alpha, k) < theta`, and return `today + k`.

All day additions use `add_days()`, which rejects `n < 0` or `int64_t` overflow (`EOVERFLOW`).

## Concurrency, threads, and crash behavior

- All functions in `ewma.cc`, `policy.cc`, and `go_math.cc` are pure, stateless, and thread-safe.
  They perform no I/O, keep no queues or mutable globals, and are called synchronously inside
  agent workers (and the simulator).
- A retry on a different day can change decay and the decision even with unchanged counters.

## Design choices and alternatives rejected

- **Shared functions.** `algo/src/fullsim_job.cc` supplies a current, tagged snapshot and
  calls `decide` without the agent’s extra first-day decay.
- **Bit-exact Go math (`go_math.cc`) with `-ffp-contract=off`.** Standard `libm` `pow`/`log`/`exp`
  can differ by 1 ULP from Go's `math` implementation, shifting threshold crossings and evaluation
  days. Golden tests check the Go-compatible routines against reference values.
- **Binary search over `go_pow` instead of closed-form `log`.** Guarantees the chosen `k` agrees
  with the exact floating-point decay computation used during future evaluations.
- **Closed-day batching instead of per-request scoring.** Bounds state writes and lets bursts
  within a day aggregate cleanly before deciding a tier move.

## Known limits

- **Delayed first evaluation over-decays later accesses.** When an object has no live state and
  accumulated accesses across several days before its first evaluation, the worker decays the
  entire `delta` from the selected job day `D`. This can cool a newly active object early.
- **Open-day access.** Even a closed hint can trigger promotion using newer cumulative counts.
- **Sizes `>= 2^63` wrap negative.** Intentional Go compatibility via `std::bit_cast<int64_t>`
  treats such sizes as `too_small`.
- **No access-class awareness.** GET, PUT, CopyObject destination, and CompleteMultipartUpload all
  contribute `1` equally to `delta`.
- **Non-current null versions.** Discovery reports no verified tag, so `no_id_tag` precedes
  `null_noncurrent` when size qualifies. See [transition limits](transitiond.md#known-limits).
