# COST MODEL IS AN EXAMPLE — RESULTS ARE NOT A RECOMMENDATION

# Storage Tiering Simulation Report

## 1. Run Metadata

- **Run ID**: `GOLDEN_2tier_infeasible`
- **Simulator Revision**: `unknown`
- **VCS Modified**: -
- **Compiler**: `GNU 13.3.0`
- **Cost Source**: `synthetic test cost model` (Unit: `cu`, Note: `test units`)

### Input Artifacts

| Input | SHA256 |
|---|---|
| `base_policy` | `a11683f436f787bb4bc5372db16980910cfbd6db8f96a303b5f1e440c3a263f3` |
| `cost` | `115a3f677310e76203d0687dd78d7af2b55466c006f49221d70e83a4842aed84` |
| `experiment` | `5b4cf223248cc059cb5caccc5c250cab1748e2bbda98974128a3786b8dc2a289` |
| `generator_config` | `62facabc3879b450d7c20f49a4a04b7cd2f853b9968b09712f8f359a72f7f62a` |
| `trace` | `d5022efa27ad6fbd73660f1e7f79cd158f162c14d6362a9d5047a85396dbb357` |
| `trace_meta` | `d45e72695bd4d6a01239593e8cd1338bef4facc593a67dc7926566deea94b9d4` |

## 2. Payback Horizon Analysis

| Category | Size | From→To | Move (cu) | Move per GiB | Saving per day | Payback days |
|---|---|---|---|---|---|---|
| 4KiB | 4096 | STANDARD→COLD | 0.756104 | 198208 | -0.00483322 | ∞ |
| 1GiB | 1073741824 | STANDARD→COLD | 1600.75 | 1600.75 | 35 | 45.7357 |

## 3. Trace Summary

| Metric | Value |
|---|---|
| Objects | 4 |
| Days | 10 |
| Windows (Train/Test) | [1, 6) / [6, 10) |
| Total Accesses | 157 |
| Accesses (Warmup) | 27 |
| Accesses (Train) | 72 |
| Accesses (Test) | 58 |
| Put-Only Objects | 0 |
| Max Daily Count | 15 |

### Class Breakdown

| Class | Objects | Accesses |
|---|---|---|
| decay | 3 | 50 |
| steady | 1 | 107 |

## 4. Size Category Summary

| Category | Size | OPT train | OPT test | Baseline train | Baseline test | Status | Chosen id | Chosen train | Chosen test | Chosen ratio train | Chosen ratio test | Train ties |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| 4KiB | 4096 | 2.91334 | 2.34682 | 3.67428 | 3.19053 | NO_FEASIBLE_CANDIDATE | `-` | - | - | - | - | - |
| 1GiB | 1073741824 | 8742.88 | 7034.32 | 10308.6 | 9360.13 | NO_FEASIBLE_CANDIDATE | `-` | - | - | - | - | - |

## Category 4KiB (4096 bytes)

### Offline Optimal (OPT)

| Window | Total | Storage | Access | Move | Transitions |
|---|---|---|---|---|---|
| Train | 2.91334 | 0.00587463 | 2.90747 | 0 | 0 |
| Test | 2.34682 | 0.00469971 | 2.34213 | 0 | 0 |
| Full | 5.26017 | 0.0105743 | 5.24959 | 0 | 0 |

### Layer A Sweep

- **Theta Grid**: min=0.1, max=2, rel_step=1, max_points=10, points=8

#### Alpha Summary

| Alpha | Source | Round | Candidates | Records train | Records test | Pairs train | Pairs test | Best feasible train | Best feasible ratio train | Best unconstrained train | Theta* id | Theta* test | Theta* ratio test |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| 0.5 | coarse | 0 | 8 | 20 | 16 | 10 | 9 | - | - | 2.91334 | `a=0.5;t=0.1;m=0` | 2.34682 | 1 |

#### Out-of-Range Statistics by Alpha

| Alpha | Records | Zero % | Below Min % | Above Max % |
|---|---|---|---|---|
| 0.5 | 20 | 0% | 0% | 55% |

#### Top-K Layer A Candidates

| ID | Alpha | Theta | Feasible Train | Train Total | Feasible Test | Test Total |
|---|---|---|---|---|---|---|
| `a=0.5;t=0.1;m=0` | 0.5 | [0.1] | false | 2.91334 | false | 2.34682 |
| `a=0.5;t=0.2;m=0` | 0.5 | [0.2] | false | 2.91334 | false | 3.92558 |

### Layer B Simulation

| ID | Alpha | Theta | Baseline | Chosen | Train Total | Train Ratio to OPT | Feasible Train | Feasible Test | Test Total | Test Ratio to OPT | Cold Ratio | Mean Latency (ms) |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| `a=0.5;t=1;m=0` | 0.5 | [1] | true | false | 3.67428 | 1.26119 | false | false | 3.19053 | 1.35951 | [0] | 10 |
| `a=0.5;t=0.1;m=0` | 0.5 | [0.1] | false | false | 2.91334 | 1 | false | false | 2.34682 | 1 | [0] | 10 |
| `a=0.5;t=0.2;m=0` | 0.5 | [0.2] | false | false | 2.91334 | 1 | false | false | 3.92558 | 1.67272 | [0] | 10 |

#### Layer B vs Layer A

| ID | m | Transitions train | Transitions test | Eval jobs train | Eval jobs test | Delta total train | Delta total test | Layer A ratio train | Layer A ratio test |
|---|---|---|---|---|---|---|---|---|---|
| `a=0.5;t=1;m=0` | 0 | 1 | 1 | 19 | 14 | 1.76906 | 4.44089e-16 | 1.86842 | 1.35951 |
| `a=0.5;t=0.1;m=0` | 0 | 0 | 0 | 17 | 15 | 4.44089e-16 | 0 | 1 | 1 |
| `a=0.5;t=0.2;m=0` | 0 | 0 | 2 | 17 | 15 | 4.44089e-16 | 4.44089e-16 | 1 | 1.67272 |

- **Pareto**: `a=0.5;t=0.1;m=0`, `a=0.5;t=0.2;m=0`

### Policy Proposal

- **Status**: `NO_FEASIBLE_CANDIDATE`
- **Stability**: k=2, Spearman=-
- **Train Ties With Chosen**: -
- **Chosen Gap**: -

No candidate satisfied objective constraints on the train window.

#### Top Violators

| ID | Violation | Train Total | Mean Latency (ms) | Cold Ratio |
|---|---|---|---|---|
| `a=0.5;t=0.1;m=0` | 9 | 2.91334 | 10 | [0] |
| `a=0.5;t=0.2;m=0` | 9 | 2.91334 | 10 | [0] |
| `a=0.5;t=1;m=0` | 9 | 3.67428 | 10 | [0] |

#### Class Breakdown

| Candidate | Class | Window | Total | Storage | Access | Move | Eval | Cold Ratio | Mean Latency (ms) |
|---|---|---|---|---|---|---|---|---|---|
| Baseline | decay | Train | 1.7345 | 0.0092392 | 0.969155 | 0.756104 | 0 | [0] | 10 |
| Baseline | decay | Test | 1.21066 | 0.0276909 | 0.426866 | 0.756104 | 0 | [0.111111] | 11.1111 |
| Baseline | steady | Train | 1.93978 | 0.00146866 | 1.93831 | 0 | 0 | [0] | 10 |
| Baseline | steady | Test | 1.97987 | 0.00117493 | 1.97869 | 0 | 0 | [0] | 10 |

## Category 1GiB (1073741824 bytes)

### Offline Optimal (OPT)

| Window | Total | Storage | Access | Move | Transitions |
|---|---|---|---|---|---|
| Train | 8742.88 | 1540 | 7202.88 | 0 | 0 |
| Test | 7034.32 | 1232 | 5802.32 | 0 | 0 |
| Full | 15777.2 | 2772 | 13005.2 | 0 | 0 |

### Layer A Sweep

- **Theta Grid**: min=0.1, max=2, rel_step=1, max_points=10, points=8

#### Alpha Summary

| Alpha | Source | Round | Candidates | Records train | Records test | Pairs train | Pairs test | Best feasible train | Best feasible ratio train | Best unconstrained train | Theta* id | Theta* test | Theta* ratio test |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| 0.5 | coarse | 0 | 8 | 20 | 16 | 10 | 9 | - | - | 8742.88 | `a=0.5;t=0.1;m=0` | 7034.32 | 1 |

#### Out-of-Range Statistics by Alpha

| Alpha | Records | Zero % | Below Min % | Above Max % |
|---|---|---|---|---|
| 0.5 | 20 | 0% | 0% | 55% |

#### Top-K Layer A Candidates

| ID | Alpha | Theta | Feasible Train | Train Total | Feasible Test | Test Total |
|---|---|---|---|---|---|---|
| `a=0.5;t=0.1;m=0` | 0.5 | [0.1] | false | 8742.88 | false | 7034.32 |
| `a=0.5;t=0.2;m=0` | 0.5 | [0.2] | false | 8742.88 | false | 10650.9 |

### Layer B Simulation

| ID | Alpha | Theta | Baseline | Chosen | Train Total | Train Ratio to OPT | Feasible Train | Feasible Test | Test Total | Test Ratio to OPT | Cold Ratio | Mean Latency (ms) |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| `a=0.5;t=1;m=0` | 0.5 | [1] | true | false | 10308.6 | 1.17909 | false | false | 9360.13 | 1.33064 | [0] | 10 |
| `a=0.5;t=0.1;m=0` | 0.5 | [0.1] | false | false | 8742.88 | 1 | false | false | 7034.32 | 1 | [0] | 10 |
| `a=0.5;t=0.2;m=0` | 0.5 | [0.2] | false | false | 8742.88 | 1 | false | false | 10650.9 | 1.51413 | [0] | 10 |

#### Layer B vs Layer A

| ID | m | Transitions train | Transitions test | Eval jobs train | Eval jobs test | Delta total train | Delta total test | Layer A ratio train | Layer A ratio test |
|---|---|---|---|---|---|---|---|---|---|
| `a=0.5;t=1;m=0` | 0 | 1 | 1 | 19 | 14 | 6316.74 | -1.81899e-12 | 1.90159 | 1.33064 |
| `a=0.5;t=0.1;m=0` | 0 | 0 | 0 | 17 | 15 | -1.81899e-12 | -9.09495e-13 | 1 | 1 |
| `a=0.5;t=0.2;m=0` | 0 | 0 | 2 | 17 | 15 | -1.81899e-12 | -1.81899e-12 | 1 | 1.51413 |

- **Pareto**: `a=0.5;t=0.1;m=0`, `a=0.5;t=0.2;m=0`

### Policy Proposal

- **Status**: `NO_FEASIBLE_CANDIDATE`
- **Stability**: k=2, Spearman=-
- **Train Ties With Chosen**: -
- **Chosen Gap**: -

No candidate satisfied objective constraints on the train window.

#### Top Violators

| ID | Violation | Train Total | Mean Latency (ms) | Cold Ratio |
|---|---|---|---|---|
| `a=0.5;t=0.1;m=0` | 9 | 8742.88 | 10 | [0] |
| `a=0.5;t=0.2;m=0` | 9 | 8742.88 | 10 | [0] |
| `a=0.5;t=1;m=0` | 9 | 10308.6 | 10 | [0] |

#### Class Breakdown

| Candidate | Class | Window | Total | Storage | Access | Move | Eval | Cold Ratio | Mean Latency (ms) |
|---|---|---|---|---|---|---|---|---|---|
| Baseline | decay | Train | 5121.71 | 1120 | 2400.96 | 1600.75 | 0 | [0] | 10 |
| Baseline | decay | Test | 4150.17 | 749 | 1800.42 | 1600.75 | 0 | [0.111111] | 11.1111 |
| Baseline | steady | Train | 5186.92 | 385 | 4801.92 | 0 | 0 | [0] | 10 |
| Baseline | steady | Test | 5209.96 | 308 | 4901.96 | 0 | 0 | [0] | 10 |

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
