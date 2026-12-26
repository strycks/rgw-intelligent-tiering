// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "tiering/algo/aggregate.h"
#include "tiering/algo/artifact.h"
#include "tiering/algo/config.h"
#include "tiering/algo/cost.h"
#include "tiering/error.h"
#include "tiering/policy.h"

namespace tiering::algo {

// Outcome path of a single worker evaluation job.
enum class JobOutcome {
  kRecalc,
  kTransition,
  kK0,
  kTooSmall,
  kNoData,
};

std::string_view job_outcome_name(JobOutcome outcome) noexcept;

// Durable per-object tiering state tracked across evaluations.
struct SimState {
  std::int64_t last_eval_day = 0;
  std::int64_t last_cnt = 0;
  double score = 0.0;

  bool operator==(const SimState&) const = default;
};

// Result of evaluating a single object job.
struct JobResult {
  JobOutcome outcome = JobOutcome::kRecalc;
  std::string new_tier;
  int new_tier_idx = -1;
  std::string move_pair;
  double move_cost = 0.0;
  // -1 when no future evaluation is scheduled (last tier, k0, or no_data).
  std::int64_t next_eval_day = -1;
  std::int64_t evaluated_day = 0;
  std::int64_t k = 0;
  double score = 0.0;

  bool operator==(const JobResult&) const = default;
};

// Policy parameter configuration evaluated by the full simulator.
struct Candidate {
  std::string id;
  double alpha = 0.0;
  std::vector<double> theta;
  std::int64_t min_object_size_bytes = 0;
  std::int64_t defer_days = 0;
  std::int64_t max_eval_horizon_days = 0;
  bool is_baseline = false;

  bool operator==(const Candidate&) const = default;
};

// Tracks pending schedule entries by day without storing per-day maps of object IDs.
// Entries inserted for day d become due starting on day d + 1.
class SimSchedule {
 public:
  // If max_scheduled_day is engaged, entries strictly greater than it are ignored
  // (used by the runner to avoid retaining entries that can never fire before end_day).
  explicit SimSchedule(std::optional<std::int64_t> max_scheduled_day = std::nullopt) noexcept
      : max_scheduled_day_(max_scheduled_day) {}

  void insert(std::int64_t day, std::int32_t obj_idx);

  // Drains all entries with day < today into `out`, sorted ascending and deduplicated.
  void pop_due(std::int64_t today, std::vector<std::int32_t>& out);

  bool contains(std::int64_t day, std::int32_t obj_idx) const;
  bool empty() const noexcept { return buckets_.empty(); }

 private:
  std::optional<std::int64_t> max_scheduled_day_;
  std::map<std::int64_t, std::vector<std::int32_t>> buckets_;
};

// Constructs a validated Policy from `base` and `cand` without mutating `base`.
// `defer_days` and `max_eval_horizon_days` override `base` only when > 0.
Result<Policy> build_policy(const Policy& base, const Candidate& cand);

// Evaluates one object job using core ewma_update, decide, and next_eval_day.
// When `st` is non-null and the job produces data (not k0/no_data), updates `*st` in place.
// Inserts any resulting hint or next evaluation day into `schedule`.
Result<JobResult> evaluate_job(std::int64_t today, std::string_view obj_id, SimState* st,
                               std::string_view cur_tier, std::int64_t cur_size,
                               std::int64_t tot_events, const Policy& pol, const CostModel& cm,
                               SimSchedule& schedule, std::int32_t obj_idx);

}  // namespace tiering::algo
