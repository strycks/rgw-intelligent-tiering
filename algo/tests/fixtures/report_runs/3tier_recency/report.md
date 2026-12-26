# Storage Tiering Simulation Report

## 1. Run Metadata

- **Run ID**: `GOLDEN_3tier_recency`
- **Simulator Revision**: `unknown`
- **VCS Modified**: -
- **Compiler**: `GNU 13.3.0`
- **Cost Source**: `synthetic test cost model` (Unit: `cu`, Note: `test units`)

### Input Artifacts

| Input | SHA256 |
|---|---|
| `base_policy` | `6b3e5bf6558aed51cac9a212c942377a534992df58a99b1916890f026ecdd17e` |
| `cost` | `cfef590f5b60aaeacc9e5ae56705d87210ffff5d166a8f7710f24bc443530fcc` |
| `experiment` | `d11a441c094650f3fe4fc5300fbb186c7d5522bc0d8258bba6844944f92bc8aa` |
| `generator_config` | `a3c39d4c49b52c39d2f53876fe7d508c8a5b75fedcaecc5409571726b98e0942` |
| `trace` | `940cb32fab0b2892ad9e48c4dc16d928e8da70b8c979a505c3f1d2246497ee98` |
| `trace_meta` | `f55a21859ee67ca810a9c6a980ba979794a70caa98fd2abe6b81f9445b4e501f` |

## 2. Payback Horizon Analysis

| Category | Size | From→To | Move (cu) | Move per GiB | Saving per day | Payback days |
|---|---|---|---|---|---|---|
| 4KiB | 4096 | STANDARD→COLD | 0.756104 | 198208 | -0.00483322 | ∞ |
| 4KiB | 4096 | STANDARD→GLACIER | 1.01612 | 266369 | -0.00129318 | ∞ |
| 4KiB | 4096 | COLD→GLACIER | 0.76955 | 201733 | 0.00354004 | 217.385 |
| 1GiB | 1073741824 | STANDARD→COLD | 1600.75 | 1600.75 | 35 | 45.7357 |
| 1GiB | 1073741824 | STANDARD→GLACIER | 4226 | 4226 | 64 | 66.0312 |
| 1GiB | 1073741824 | COLD→GLACIER | 5125.75 | 5125.75 | 29 | 176.75 |

## 3. Trace Summary

| Metric | Value |
|---|---|
| Objects | 6 |
| Days | 12 |
| Windows (Train/Test) | [1, 7) / [7, 12) |
| Total Accesses | 157 |
| Accesses (Warmup) | 29 |
| Accesses (Train) | 86 |
| Accesses (Test) | 42 |
| Put-Only Objects | 0 |
| Max Daily Count | 16 |

### Class Breakdown

| Class | Objects | Accesses |
|---|---|---|
| decay | 3 | 56 |
| steady | 3 | 101 |

## 4. Size Category Summary

| Category | Size | OPT train | OPT test | Baseline train | Baseline test | Status | Chosen id | Chosen train | Chosen test | Chosen ratio train | Chosen ratio test | Train ties |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| 4KiB | 4096 | 3.48338 | 1.70483 | 6.01337 | 4.80127 | FEASIBLE | `a=0.2;t=0.2,0.1;m=0` | 3.48338 | 1.70483 | 1 | 1 | 2 |
| 1GiB | 1073741824 | 11375.4 | 5871.68 | 19257.9 | 19364.7 | FEASIBLE | `a=0.2;t=0.2,0.1;m=0` | 11375.4 | 6511.68 | 1 | 1.109 | 2 |

## 4a. EWMA vs Recency Baseline (AWS Intelligent-Tiering)

Recency baseline: `idle_days` = [2 5], `min_object_size_bytes` = 4096.

Recency moves an object to tier j once it has not been accessed for `idle_days[j-1]` consecutive days and returns it to the first tier the day after any access; objects smaller than `min_object_size_bytes` never move. Move costs come from the cost model; the Intelligent-Tiering monitoring fee and its free tier moves are not modelled. The Archive Access and Deep Archive Access tiers, which do not give instant access, are not simulated, and the simulator simplifications in README §7 apply to both policies. EWMA is the candidate chosen on the train window (`proposal.json`); its test numbers are out-of-sample, while recency has no fitted parameters.

#### Test window

| Category | OPT | EWMA | Recency | Recency / EWMA | EWMA ratio to OPT | Recency ratio to OPT | EWMA moves | Recency moves | EWMA feasible | Recency feasible | Recency cold ratio |
|---|---|---|---|---|---|---|---|---|---|---|---|
| 4KiB | 1.70483 | 1.70483 | 4.80127 | 2.81627 | 1 | 2.81627 | 0 | 4 | true | true | [0, 0] |
| 1GiB | 5871.68 | 6511.68 | 19364.7 | 2.97384 | 1.109 | 3.29798 | 0 | 4 | true | true | [0, 0] |

#### Train window

| Category | OPT | EWMA | Recency | Recency / EWMA | EWMA ratio to OPT | Recency ratio to OPT | EWMA moves | Recency moves | EWMA feasible | Recency feasible | Recency cold ratio |
|---|---|---|---|---|---|---|---|---|---|---|---|
| 4KiB | 3.48338 | 3.48338 | 4.24432 | 1.21845 | 1 | 1.21845 | 0 | 1 | true | true | [0, 0] |
| 1GiB | 11375.4 | 11375.4 | 12941.2 | 1.13764 | 1 | 1.13764 | 0 | 1 | true | true | [0, 0] |

## Category 4KiB (4096 bytes)

### Offline Optimal (OPT)

| Window | Total | Storage | Access | Move | Transitions |
|---|---|---|---|---|---|
| Train | 3.48338 | 0.0105743 | 3.47281 | 0 | 0 |
| Test | 1.70483 | 0.00881195 | 1.69602 | 0 | 0 |
| Full | 5.18821 | 0.0193863 | 5.16883 | 0 | 0 |

### Layer A Sweep

- **Theta Grid**: min=0.1, max=2, rel_step=1, max_points=10, points=9

#### Alpha Summary

| Alpha | Source | Round | Candidates | Records train | Records test | Pairs train | Pairs test | Best feasible train | Best feasible ratio train | Best unconstrained train | Theta* id | Theta* test | Theta* ratio test |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| 0.2 | coarse | 0 | 36 | 36 | 30 | 18 | 11 | 3.48338 | 1 | 3.48338 | `a=0.2;t=0.2,0.1;m=0` | 1.70483 | 1 |
| 0.5 | coarse | 0 | 36 | 36 | 30 | 17 | 14 | 3.48338 | 1 | 3.48338 | `a=0.5;t=0.2,0.1;m=0` | 4.77227 | 2.79926 |

#### Out-of-Range Statistics by Alpha

| Alpha | Records | Zero % | Below Min % | Above Max % |
|---|---|---|---|---|
| 0.2 | 36 | 0% | 0% | 19.4444% |
| 0.5 | 36 | 0% | 0% | 52.7778% |

#### Top-K Layer A Candidates

| ID | Alpha | Theta | Feasible Train | Train Total | Feasible Test | Test Total |
|---|---|---|---|---|---|---|
| `a=0.2;t=0.2,0.1;m=0` | 0.2 | [0.2, 0.1] | true | 3.48338 | true | 1.70483 |
| `a=0.5;t=0.2,0.1;m=0` | 0.5 | [0.2, 0.1] | true | 3.48338 | true | 4.77227 |
| `a=0.5;t=0.25,0.1;m=0` | 0.5 | [0.25, 0.1] | true | 3.48338 | true | 5.53321 |

### Layer B Simulation

| ID | Alpha | Theta | Baseline | Chosen | Train Total | Train Ratio to OPT | Feasible Train | Feasible Test | Test Total | Test Ratio to OPT | Cold Ratio | Mean Latency (ms) |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| `a=0.5;t=1,0.25;m=0` | 0.5 | [1, 0.25] | true | false | 6.01337 | 1.7263 | true | true | 4.80127 | 2.81627 | [0.0465116, 0] | 10.4651 |
| `a=0.2;t=0.2,0.1;m=0` | 0.2 | [0.2, 0.1] | false | true | 3.48338 | 1 | true | true | 1.70483 | 1 | [0, 0] | 10 |
| `a=0.5;t=0.2,0.1;m=0` | 0.5 | [0.2, 0.1] | false | false | 3.48338 | 1 | true | true | 4.77227 | 2.79926 | [0, 0] | 10 |
| `a=0.5;t=0.25,0.1;m=0` | 0.5 | [0.25, 0.1] | false | false | 3.48338 | 1 | true | true | 5.53321 | 3.2456 | [0, 0] | 10 |

#### Layer B vs Layer A

| ID | m | Transitions train | Transitions test | Eval jobs train | Eval jobs test | Delta total train | Delta total test | Layer A ratio train | Layer A ratio test |
|---|---|---|---|---|---|---|---|---|---|
| `a=0.5;t=1,0.25;m=0` | 0 | 3 | 4 | 36 | 24 | -8.88178e-16 | 0.75893 | 1.7263 | 3.26143 |
| `a=0.2;t=0.2,0.1;m=0` | 0 | 0 | 0 | 35 | 21 | 0 | 4.44089e-16 | 1 | 1 |
| `a=0.5;t=0.2,0.1;m=0` | 0 | 0 | 4 | 35 | 29 | 0 | 0 | 1 | 2.79926 |
| `a=0.5;t=0.25,0.1;m=0` | 0 | 0 | 5 | 36 | 29 | 0 | 0 | 1 | 3.2456 |

- **Pareto**: `a=0.2;t=0.2,0.1;m=0`, `a=0.5;t=0.2,0.1;m=0`, `a=0.5;t=0.25,0.1;m=0`

### Policy Proposal

- **Status**: `FEASIBLE`
- **Chosen Candidate ID**: `a=0.2;t=0.2,0.1;m=0`
- **Stability**: k=3, Spearman=-
- **Train Ties With Chosen**: 2
- **Chosen Gap**: Train Total=3.48338, Test Total=1.70483

#### Proposed Policy (`proposed_policy.json`)

```json
{
  "ewma_alpha": 0.2,
  "tiers": [
    {
      "storage_class": "STANDARD",
      "also_matches": [],
      "min_score": 0.2
    },
    {
      "storage_class": "COLD",
      "also_matches": [],
      "min_score": 0.1
    },
    {
      "storage_class": "GLACIER",
      "also_matches": [],
      "min_score": 0
    }
  ],
  "min_object_size_bytes": 0,
  "defer_days": 1,
  "max_eval_horizon_days": 30
}
```

#### Class Breakdown

| Candidate | Class | Window | Total | Storage | Access | Move | Eval | Cold Ratio | Mean Latency (ms) |
|---|---|---|---|---|---|---|---|---|---|
| Chosen | decay | Train | 1.33788 | 0.00528717 | 1.33259 | 0 | 0 | [0, 0] | 10 |
| Chosen | decay | Test | 0.0851689 | 0.00440598 | 0.0807629 | 0 | 0 | [0, 0] | 10 |
| Chosen | steady | Train | 2.14551 | 0.00528717 | 2.14022 | 0 | 0 | [0, 0] | 10 |
| Chosen | steady | Test | 1.61966 | 0.00440598 | 1.61526 | 0 | 0 | [0, 0] | 10 |
| Baseline | decay | Train | 2.09881 | 0.0101204 | 1.33259 | 0.756104 | 0 | [0, 0] | 10 |
| Baseline | decay | Test | 3.18161 | 0.0495377 | 0.0807629 | 3.05131 | 0 | [0, 0] | 10 |
| Baseline | steady | Train | 3.91456 | 0.0101204 | 2.39395 | 1.51049 | 0 | [0.0754717, 0] | 10.7547 |
| Baseline | steady | Test | 1.61966 | 0.00440598 | 1.61526 | 0 | 0 | [0, 0] | 10 |

## Category 1GiB (1073741824 bytes)

### Offline Optimal (OPT)

| Window | Total | Storage | Access | Move | Transitions |
|---|---|---|---|---|---|
| Train | 11375.4 | 2772 | 8603.44 | 0 | 0 |
| Test | 5871.68 | 1670 | 4201.68 | 0 | 0 |
| Full | 17887.1 | 5082 | 12805.1 | 0 | 0 |

### Layer A Sweep

- **Theta Grid**: min=0.1, max=2, rel_step=1, max_points=10, points=9

#### Alpha Summary

| Alpha | Source | Round | Candidates | Records train | Records test | Pairs train | Pairs test | Best feasible train | Best feasible ratio train | Best unconstrained train | Theta* id | Theta* test | Theta* ratio test |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| 0.2 | coarse | 0 | 36 | 36 | 30 | 18 | 11 | 11375.4 | 1 | 11375.4 | `a=0.2;t=0.2,0.1;m=0` | 6511.68 | 1.109 |
| 0.5 | coarse | 0 | 36 | 36 | 30 | 17 | 14 | 11375.4 | 1 | 11375.4 | `a=0.5;t=0.2,0.1;m=0` | 19574.7 | 3.33374 |

#### Out-of-Range Statistics by Alpha

| Alpha | Records | Zero % | Below Min % | Above Max % |
|---|---|---|---|---|
| 0.2 | 36 | 0% | 0% | 19.4444% |
| 0.5 | 36 | 0% | 0% | 52.7778% |

#### Top-K Layer A Candidates

| ID | Alpha | Theta | Feasible Train | Train Total | Feasible Test | Test Total |
|---|---|---|---|---|---|---|
| `a=0.2;t=0.2,0.1;m=0` | 0.2 | [0.2, 0.1] | true | 11375.4 | true | 6511.68 |
| `a=0.5;t=0.2,0.1;m=0` | 0.5 | [0.2, 0.1] | true | 11375.4 | true | 19574.7 |
| `a=0.5;t=0.25,0.1;m=0` | 0.5 | [0.25, 0.1] | true | 11375.4 | true | 21140.4 |

### Layer B Simulation

| ID | Alpha | Theta | Baseline | Chosen | Train Total | Train Ratio to OPT | Feasible Train | Feasible Test | Test Total | Test Ratio to OPT | Cold Ratio | Mean Latency (ms) |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| `a=0.5;t=1,0.25;m=0` | 0.5 | [1, 0.25] | true | false | 19257.9 | 1.69294 | true | true | 19364.7 | 3.29798 | [0.0465116, 0] | 10.4651 |
| `a=0.2;t=0.2,0.1;m=0` | 0.2 | [0.2, 0.1] | false | true | 11375.4 | 1 | true | true | 6511.68 | 1.109 | [0, 0] | 10 |
| `a=0.5;t=0.2,0.1;m=0` | 0.5 | [0.2, 0.1] | false | false | 11375.4 | 1 | true | true | 19574.7 | 3.33374 | [0, 0] | 10 |
| `a=0.5;t=0.25,0.1;m=0` | 0.5 | [0.25, 0.1] | false | false | 11375.4 | 1 | true | true | 21140.4 | 3.60041 | [0, 0] | 10 |

#### Layer B vs Layer A

| ID | m | Transitions train | Transitions test | Eval jobs train | Eval jobs test | Delta total train | Delta total test | Layer A ratio train | Layer A ratio test |
|---|---|---|---|---|---|---|---|---|---|
| `a=0.5;t=1,0.25;m=0` | 0 | 3 | 4 | 36 | 24 | -1.09139e-11 | 5038.75 | 1.69294 | 4.15612 |
| `a=0.2;t=0.2,0.1;m=0` | 0 | 0 | 0 | 35 | 21 | 3.63798e-12 | 0 | 1 | 1.109 |
| `a=0.5;t=0.2,0.1;m=0` | 0 | 0 | 4 | 35 | 29 | 3.63798e-12 | -3.63798e-12 | 1 | 3.33374 |
| `a=0.5;t=0.25,0.1;m=0` | 0 | 0 | 5 | 36 | 29 | 3.63798e-12 | -3.63798e-12 | 1 | 3.60041 |

- **Pareto**: `a=0.2;t=0.2,0.1;m=0`, `a=0.5;t=0.2,0.1;m=0`, `a=0.5;t=0.25,0.1;m=0`

### Policy Proposal

- **Status**: `FEASIBLE`
- **Chosen Candidate ID**: `a=0.2;t=0.2,0.1;m=0`
- **Stability**: k=3, Spearman=-
- **Train Ties With Chosen**: 2
- **Chosen Gap**: Train Total=11375.4, Test Total=6511.68

#### Proposed Policy (`proposed_policy.json`)

```json
{
  "ewma_alpha": 0.2,
  "tiers": [
    {
      "storage_class": "STANDARD",
      "also_matches": [],
      "min_score": 0.2
    },
    {
      "storage_class": "COLD",
      "also_matches": [],
      "min_score": 0.1
    },
    {
      "storage_class": "GLACIER",
      "also_matches": [],
      "min_score": 0
    }
  ],
  "min_object_size_bytes": 0,
  "defer_days": 1,
  "max_eval_horizon_days": 30
}
```

#### Class Breakdown

| Candidate | Class | Window | Total | Storage | Access | Move | Eval | Cold Ratio | Mean Latency (ms) |
|---|---|---|---|---|---|---|---|---|---|
| Chosen | decay | Train | 4687.32 | 1386 | 3301.32 | 0 | 0 | [0, 0] | 10 |
| Chosen | decay | Test | 1355.08 | 1155 | 200.08 | 0 | 0 | [0, 0] | 10 |
| Chosen | steady | Train | 6688.12 | 1386 | 5302.12 | 0 | 0 | [0, 0] | 10 |
| Chosen | steady | Test | 5156.6 | 1155 | 4001.6 | 0 | 0 | [0, 0] | 10 |
| Baseline | decay | Train | 6253.07 | 1351 | 3301.32 | 1600.75 | 0 | [0, 0] | 10 |
| Baseline | decay | Test | 14208.1 | 555 | 200.08 | 13453 | 0 | [0, 0] | 10 |
| Baseline | steady | Train | 13004.9 | 1351 | 8902.36 | 2751.5 | 0 | [0.0754717, 0] | 10.7547 |
| Baseline | steady | Test | 5156.6 | 1155 | 4001.6 | 0 | 0 | [0, 0] | 10 |

## 6. Simulator Simplifications and Limits

### Simulator Simplifications

1. Transitions always succeed immediately; no STALE/BUSY/errors, no lease/PENDING.
2. No cross-day counter ingestion: counters read at the start of `today` include only accesses up to `today − 1`.
3. Every object is unversioned, current and has a real `id_tag`; `no_id_tag`, `null_noncurrent` and delete markers are not simulated.
4. The trace is a matrix of daily access counts. Every object is created by a PUT on day 0 (counted in `y_0`), starts in the first tier of the policy and lives until the end of the trace; DELETE and re-creation are not simulated.
5. Scheduler/queue delay, multiple workers, clock skew and the reconciler are not simulated.
6. Request filtering (HEAD, LIST, failed requests) happens before the trace is built; every count is a successful data access.
7. Every counted access is priced as a GET that reads the whole object (no byte ranges).
8. All objects of a size category have the same size; each category is simulated independently on the same trace.

### Lower Bound is not a Policy

OPT computes the dynamic programming lower bound over known futures (Viterbi offline optimal). It serves as a benchmark bound, not an online causal tiering policy.
