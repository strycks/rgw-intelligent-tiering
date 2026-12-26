# COST MODEL IS AN EXAMPLE — RESULTS ARE NOT A RECOMMENDATION

# Storage Tiering Simulation Report

## 1. Run Metadata

- **Run ID**: `GOLDEN_4tier_recency`
- **Simulator Revision**: `unknown`
- **VCS Modified**: -
- **Compiler**: `GNU 13.3.0`
- **Cost Source**: `synthetic test cost model` (Unit: `cu`, Note: `test units`)

### Input Artifacts

| Input | SHA256 |
|---|---|
| `base_policy` | `dd2fc8424f1876ddab15f5bdf64f5c96d2c3647905821cc3c4fc177f6660f8db` |
| `cost` | `37b0c877562253053b851865b5d2099ad108c146a9b8b06766b663044e3b19ba` |
| `experiment` | `45625a2455ac942721e8fc011df0eb3cc99c27c8e8b3fd1747c3fe8f63eb4096` |
| `generator_config` | `bae8dca6750a470cf76b839700f045d46999dbf575d3bfb79565a676a389493c` |
| `trace` | `a13142b07e31dd9df957a3520827ca45918984566eaed63d834eac75c17636e2` |
| `trace_meta` | `fdb7df468aa8e38362221be9e1331b48f4c2386159781e18b1887fad298dc745` |

## 2. Payback Horizon Analysis

| Category | Size | From→To | Move (cu) | Move per GiB | Saving per day | Payback days |
|---|---|---|---|---|---|---|
| 4KiB | 4096 | STANDARD→IA | 0.75515 | 197958 | -0.00270844 | ∞ |
| 4KiB | 4096 | STANDARD→COLD | 1.0061 | 263744 | -0.00331879 | ∞ |
| 4KiB | 4096 | STANDARD→GLACIER | 1.26612 | 331905 | -0.00087738 | ∞ |
| 4KiB | 4096 | IA→COLD | 0.759537 | 199108 | -0.000610352 | ∞ |
| 4KiB | 4096 | IA→GLACIER | 1.01955 | 267269 | 0.00183105 | 556.81 |
| 4KiB | 4096 | COLD→GLACIER | 0.76955 | 201733 | 0.00244141 | 315.208 |
| 1MiB | 1048576 | STANDARD→IA | 2.06836 | 2118 | 0.0390625 | 52.95 |
| 1MiB | 1048576 | STANDARD→COLD | 2.5625 | 2624 | 0.0585938 | 43.7333 |
| 1MiB | 1048576 | STANDARD→GLACIER | 5.37598 | 5505 | 0.078125 | 68.8125 |
| 1MiB | 1048576 | IA→COLD | 3.19141 | 3268 | 0.0195312 | 163.4 |
| 1MiB | 1048576 | IA→GLACIER | 6.00488 | 6149 | 0.0390625 | 153.725 |
| 1MiB | 1048576 | COLD→GLACIER | 5.75488 | 5893 | 0.0195312 | 294.65 |

## 3. Trace Summary

| Metric | Value |
|---|---|
| Objects | 6 |
| Days | 14 |
| Windows (Train/Test) | [1, 8) / [8, 14) |
| Total Accesses | 247 |
| Accesses (Warmup) | 26 |
| Accesses (Train) | 135 |
| Accesses (Test) | 86 |
| Put-Only Objects | 0 |
| Max Daily Count | 14 |

### Class Breakdown

| Class | Objects | Accesses |
|---|---|---|
| decay | 4 | 95 |
| steady | 2 | 152 |

## 4. Size Category Summary

| Category | Size | OPT train | OPT test | Baseline train | Baseline test | Status | Chosen id | Chosen train | Chosen test | Chosen ratio train | Chosen ratio test | Train ties |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| 4KiB | 4096 | 5.46592 | 3.48517 | 8.46445 | 11.2855 | FEASIBLE | `a=0.5;t=0.8,0.4,0.1;m=0` | 8.46445 | 10.6062 | 1.54859 | 3.04324 | 1 |
| 1MiB | 1048576 | 22.275 | 15.0025 | 30.9091 | 52.4962 | FEASIBLE | `a=0.5;t=0.8,0.4,0.1;m=0` | 30.9091 | 42.0613 | 1.38761 | 2.80362 | 1 |

## 4a. EWMA vs Recency Baseline (AWS Intelligent-Tiering)

Recency baseline: `idle_days` = [2 4 7], `min_object_size_bytes` = 4096.

Recency moves an object to tier j once it has not been accessed for `idle_days[j-1]` consecutive days and returns it to the first tier the day after any access; objects smaller than `min_object_size_bytes` never move. Move costs come from the cost model; the Intelligent-Tiering monitoring fee and its free tier moves are not modelled. The Archive Access and Deep Archive Access tiers, which do not give instant access, are not simulated, and the simulator simplifications in README §7 apply to both policies. EWMA is the candidate chosen on the train window (`proposal.json`); its test numbers are out-of-sample, while recency has no fitted parameters.

#### Test window

| Category | OPT | EWMA | Recency | Recency / EWMA | EWMA ratio to OPT | Recency ratio to OPT | EWMA moves | Recency moves | EWMA feasible | Recency feasible | Recency cold ratio |
|---|---|---|---|---|---|---|---|---|---|---|---|
| 4KiB | 3.48517 | 10.6062 | 13.2888 | 1.25293 | 3.04324 | 3.81297 | 9 | 12 | true | true | [0.104651, 0.0116279, 0] |
| 1MiB | 15.0025 | 42.0613 | 48.1102 | 1.14381 | 2.80362 | 3.20681 | 9 | 12 | true | true | [0.104651, 0.0116279, 0] |

#### Train window

| Category | OPT | EWMA | Recency | Recency / EWMA | EWMA ratio to OPT | Recency ratio to OPT | EWMA moves | Recency moves | EWMA feasible | Recency feasible | Recency cold ratio |
|---|---|---|---|---|---|---|---|---|---|---|---|
| 4KiB | 5.46592 | 8.46445 | 7.8256 | 0.924525 | 1.54859 | 1.43171 | 3 | 3 | true | true | [0.0148148, 0, 0] |
| 1MiB | 22.275 | 30.9091 | 30.0054 | 0.970764 | 1.38761 | 1.34704 | 3 | 3 | true | true | [0.0148148, 0, 0] |

## Category 4KiB (4096 bytes)

### Offline Optimal (OPT)

| Window | Total | Storage | Access | Move | Transitions |
|---|---|---|---|---|---|
| Train | 5.46592 | 0.0144196 | 5.4515 | 0 | 0 |
| Test | 3.48517 | 0.0123596 | 3.47281 | 0 | 0 |
| Full | 8.95108 | 0.0267792 | 8.9243 | 0 | 0 |

### Layer A Sweep

- **Theta Grid**: min=0.1, max=2, rel_step=1, max_points=10, points=8

#### Alpha Summary

| Alpha | Source | Round | Candidates | Records train | Records test | Pairs train | Pairs test | Best feasible train | Best feasible ratio train | Best unconstrained train | Theta* id | Theta* test | Theta* ratio test |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| 0.2 | coarse | 0 | 1 | 42 | 36 | 21 | 12 | 11.1107 | 2.03272 | 11.1107 | `a=0.2;t=0.8,0.4,0.1;m=0` | 4.44113 | 1.2743 |
| 0.5 | coarse | 0 | 1 | 42 | 36 | 19 | 22 | 8.97574 | 1.64213 | 8.97574 | `a=0.5;t=0.8,0.4,0.1;m=0` | 10.6062 | 3.04324 |

#### Out-of-Range Statistics by Alpha

| Alpha | Records | Zero % | Below Min % | Above Max % |
|---|---|---|---|---|
| 0.2 | 42 | 0% | 0% | 26.1905% |
| 0.5 | 42 | 0% | 0% | 50% |

#### Top-K Layer A Candidates

| ID | Alpha | Theta | Feasible Train | Train Total | Feasible Test | Test Total |
|---|---|---|---|---|---|---|
| `a=0.5;t=0.8,0.4,0.1;m=0` | 0.5 | [0.8, 0.4, 0.1] | true | 8.97574 | true | 10.6062 |
| `a=0.2;t=0.8,0.4,0.1;m=0` | 0.2 | [0.8, 0.4, 0.1] | true | 11.1107 | true | 4.44113 |

### Layer B Simulation

| ID | Alpha | Theta | Baseline | Chosen | Train Total | Train Ratio to OPT | Feasible Train | Feasible Test | Test Total | Test Ratio to OPT | Cold Ratio | Mean Latency (ms) |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| `a=0.5;t=1,0.5,0.2;m=0` | 0.5 | [1, 0.5, 0.2] | true | false | 8.46445 | 1.54859 | true | true | 11.2855 | 3.23814 | [0.0148148, 0.0148148, 0] | 5.37037 |
| `a=0.5;t=0.8,0.4,0.1;m=0` | 0.5 | [0.8, 0.4, 0.1] | false | true | 8.46445 | 1.54859 | true | true | 10.6062 | 3.04324 | [0.0148148, 0.0148148, 0] | 5.37037 |
| `a=0.2;t=0.8,0.4,0.1;m=0` | 0.2 | [0.8, 0.4, 0.1] | false | false | 11.1107 | 2.03272 | true | true | 4.44113 | 1.2743 | [0.0592593, 0, 0] | 5.59259 |

#### Layer B vs Layer A

| ID | m | Transitions train | Transitions test | Eval jobs train | Eval jobs test | Delta total train | Delta total test | Layer A ratio train | Layer A ratio test |
|---|---|---|---|---|---|---|---|---|---|
| `a=0.5;t=1,0.5,0.2;m=0` | 0 | 3 | 8 | 41 | 34 | 0.511292 | 0.510147 | 1.64213 | 3.38452 |
| `a=0.5;t=0.8,0.4,0.1;m=0` | 0 | 3 | 9 | 41 | 36 | 0.511292 | 1.77636e-15 | 1.64213 | 3.04324 |
| `a=0.2;t=0.8,0.4,0.1;m=0` | 0 | 7 | 1 | 42 | 33 | 5.32907e-15 | 0 | 2.03272 | 1.2743 |

- **Pareto**: `a=0.5;t=0.8,0.4,0.1;m=0`, `a=0.5;t=1,0.5,0.2;m=0`

### Policy Proposal

- **Status**: `FEASIBLE`
- **Chosen Candidate ID**: `a=0.5;t=0.8,0.4,0.1;m=0`
- **Stability**: k=3, Spearman=-0.866025
- **Train Ties With Chosen**: 1
- **Chosen Gap**: Train Total=8.46445, Test Total=10.6062

#### Proposed Policy (`proposed_policy.json`)

```json
{
  "ewma_alpha": 0.5,
  "tiers": [
    {
      "storage_class": "STANDARD",
      "also_matches": [],
      "min_score": 0.8
    },
    {
      "storage_class": "IA",
      "also_matches": [],
      "min_score": 0.4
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
| Chosen | decay | Train | 5.47142 | 0.0156403 | 2.69014 | 2.76564 | 0 | [0.0327869, 0.0327869, 0] | 5.81967 |
| Chosen | decay | Test | 7.89653 | 0.0389862 | 1.03755 | 6.82 | 0 | [0.157895, 0.105263, 0] | 8.15789 |
| Chosen | steady | Train | 2.99304 | 0.00480652 | 2.98823 | 0 | 0 | [0, 0, 0] | 5 |
| Chosen | steady | Test | 2.70968 | 0.00411987 | 2.70556 | 0 | 0 | [0, 0, 0] | 5 |
| Baseline | decay | Train | 5.47142 | 0.0156403 | 2.69014 | 2.76564 | 0 | [0.0327869, 0.0327869, 0] | 5.81967 |
| Baseline | decay | Test | 8.57579 | 0.0395203 | 1.93861 | 6.59766 | 0 | [0.210526, 0.105263, 0.0526316] | 10.2632 |
| Baseline | steady | Train | 2.99304 | 0.00480652 | 2.98823 | 0 | 0 | [0, 0, 0] | 5 |
| Baseline | steady | Test | 2.70968 | 0.00411987 | 2.70556 | 0 | 0 | [0, 0, 0] | 5 |

## Category 1MiB (1048576 bytes)

### Offline Optimal (OPT)

| Window | Total | Storage | Access | Move | Transitions |
|---|---|---|---|---|---|
| Train | 22.275 | 3.69141 | 18.5836 | 0 | 0 |
| Test | 15.0025 | 3.16406 | 11.8384 | 0 | 0 |
| Full | 37.2775 | 6.85547 | 30.422 | 0 | 0 |

### Layer A Sweep

- **Theta Grid**: min=0.1, max=2, rel_step=1, max_points=10, points=8

#### Alpha Summary

| Alpha | Source | Round | Candidates | Records train | Records test | Pairs train | Pairs test | Best feasible train | Best feasible ratio train | Best unconstrained train | Theta* id | Theta* test | Theta* ratio test |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| 0.2 | coarse | 0 | 1 | 42 | 36 | 21 | 12 | 43.3235 | 1.94494 | 43.3235 | `a=0.2;t=0.8,0.4,0.1;m=0` | 20.3559 | 1.35683 |
| 0.5 | coarse | 0 | 1 | 42 | 36 | 19 | 22 | 33.5673 | 1.50695 | 33.5673 | `a=0.5;t=0.8,0.4,0.1;m=0` | 42.0613 | 2.80362 |

#### Out-of-Range Statistics by Alpha

| Alpha | Records | Zero % | Below Min % | Above Max % |
|---|---|---|---|---|
| 0.2 | 42 | 0% | 0% | 26.1905% |
| 0.5 | 42 | 0% | 0% | 50% |

#### Top-K Layer A Candidates

| ID | Alpha | Theta | Feasible Train | Train Total | Feasible Test | Test Total |
|---|---|---|---|---|---|---|
| `a=0.5;t=0.8,0.4,0.1;m=0` | 0.5 | [0.8, 0.4, 0.1] | true | 33.5673 | true | 42.0613 |
| `a=0.2;t=0.8,0.4,0.1;m=0` | 0.2 | [0.8, 0.4, 0.1] | true | 43.3235 | true | 20.3559 |

### Layer B Simulation

| ID | Alpha | Theta | Baseline | Chosen | Train Total | Train Ratio to OPT | Feasible Train | Feasible Test | Test Total | Test Ratio to OPT | Cold Ratio | Mean Latency (ms) |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| `a=0.5;t=1,0.5,0.2;m=0` | 0.5 | [1, 0.5, 0.2] | true | false | 30.9091 | 1.38761 | true | true | 52.4962 | 3.49917 | [0.0148148, 0.0148148, 0] | 5.37037 |
| `a=0.5;t=0.8,0.4,0.1;m=0` | 0.5 | [0.8, 0.4, 0.1] | false | true | 30.9091 | 1.38761 | true | true | 42.0613 | 2.80362 | [0.0148148, 0.0148148, 0] | 5.37037 |
| `a=0.2;t=0.8,0.4,0.1;m=0` | 0.2 | [0.8, 0.4, 0.1] | false | false | 43.3235 | 1.94494 | true | true | 20.3559 | 1.35683 | [0.0592593, 0, 0] | 5.59259 |

#### Layer B vs Layer A

| ID | m | Transitions train | Transitions test | Eval jobs train | Eval jobs test | Delta total train | Delta total test | Layer A ratio train | Layer A ratio test |
|---|---|---|---|---|---|---|---|---|---|
| `a=0.5;t=1,0.5,0.2;m=0` | 0 | 3 | 8 | 41 | 34 | 2.6582 | 2.92188 | 1.50695 | 3.69393 |
| `a=0.5;t=0.8,0.4,0.1;m=0` | 0 | 3 | 9 | 41 | 36 | 2.6582 | 0 | 1.50695 | 2.80362 |
| `a=0.2;t=0.8,0.4,0.1;m=0` | 0 | 7 | 1 | 42 | 33 | 7.10543e-15 | 3.55271e-15 | 1.94494 | 1.35683 |

- **Pareto**: `a=0.5;t=0.8,0.4,0.1;m=0`, `a=0.5;t=1,0.5,0.2;m=0`

### Policy Proposal

- **Status**: `FEASIBLE`
- **Chosen Candidate ID**: `a=0.5;t=0.8,0.4,0.1;m=0`
- **Stability**: k=3, Spearman=-0.866025
- **Train Ties With Chosen**: 1
- **Chosen Gap**: Train Total=30.9091, Test Total=42.0613

#### Proposed Policy (`proposed_policy.json`)

```json
{
  "ewma_alpha": 0.5,
  "tiers": [
    {
      "storage_class": "STANDARD",
      "also_matches": [],
      "min_score": 0.8
    },
    {
      "storage_class": "IA",
      "also_matches": [],
      "min_score": 0.4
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
| Chosen | decay | Train | 19.492 | 2.36328 | 10.3748 | 6.75391 | 0 | [0.0327869, 0.0327869, 0] | 5.81967 |
| Chosen | decay | Test | 31.7837 | 1.60156 | 5.51219 | 24.6699 | 0 | [0.157895, 0.105263, 0] | 8.15789 |
| Chosen | steady | Train | 11.417 | 1.23047 | 10.1866 | 0 | 0 | [0, 0, 0] | 5 |
| Chosen | steady | Test | 10.2777 | 1.05469 | 9.22297 | 0 | 0 | [0, 0, 0] | 5 |
| Baseline | decay | Train | 19.492 | 2.36328 | 10.3748 | 6.75391 | 0 | [0.0327869, 0.0327869, 0] | 5.81967 |
| Baseline | decay | Test | 42.2186 | 1.48438 | 9.23422 | 31.5 | 0 | [0.210526, 0.105263, 0.0526316] | 10.2632 |
| Baseline | steady | Train | 11.417 | 1.23047 | 10.1866 | 0 | 0 | [0, 0, 0] | 5 |
| Baseline | steady | Test | 10.2777 | 1.05469 | 9.22297 | 0 | 0 | [0, 0, 0] | 5 |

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
