// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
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

inline constexpr std::string_view kSchemaFullSimV1 = "rgw-tiering-algo/fullsim/v1";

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

// Execution parameters for full day-by-day simulation.
struct SimulationConfig {
  const CostModel* cost_model = nullptr;
  Policy base_policy;
  std::int64_t warmup_days = 0;
  // Train is [start_day + warmup_days, split_day), test is [split_day, start_day + n_days).
  std::int64_t split_day = 0;
  int initial_tier = 0;
  std::string initial_storage_class;
  std::map<std::string, std::string> labels;  // Object ID -> class fallback
  bool record_details = false;
};

// Counts of evaluated jobs grouped by execution path.
struct JobPathCounts {
  std::int64_t recalc = 0;
  std::int64_t transition = 0;
  std::int64_t k0 = 0;
  std::int64_t too_small = 0;

  std::map<std::string, std::int64_t> to_map() const;
  bool operator==(const JobPathCounts&) const = default;
};

// Full simulation metrics for a single candidate.
struct CandidateResult {
  Candidate candidate;
  WindowMetrics train;
  WindowMetrics test;
  JobPathCounts jobs_by_path;
  std::map<std::string, std::int64_t> transitions;
  std::vector<double> final_tier_fraction;
  std::map<std::string, ClassWindowMetrics> by_class;
};

// Optional day-by-day inspection state recorded when SimulationConfig::record_details is true.
struct DetailedHistory {
  std::map<std::int32_t, std::map<std::int64_t, std::string>> tier_by_day;
  std::map<std::int32_t, std::map<std::int64_t, double>> score_by_day;
  std::map<std::int32_t, std::vector<std::int64_t>> job_days;
  std::map<std::int32_t, std::map<std::int64_t, std::int64_t>> k_by_day;
  std::map<std::int32_t, std::map<std::int64_t, std::int64_t>> next_day_by_day;
};

struct RunCandidateOutput {
  CandidateResult result;
  std::optional<DetailedHistory> history;
};

struct FullSimulationOutput {
  std::string schema;
  std::vector<CandidateResult> candidates;
};

struct DayAccessItem {
  std::int32_t obj_idx = 0;
  std::uint32_t count = 0;
};

// Callers must supply non-negative start_day and n_days without int64 overflow, objects with
// obj.index equal to their position (and unique IDs when using labels), and any
// PreprocessedDataset built for the same object count and day range.
class PreprocessedDataset {
 public:
  std::int64_t start_day() const noexcept { return start_day_; }

  std::int64_t n_days() const noexcept { return n_days_; }

  std::size_t n_objects() const noexcept { return n_objects_; }

  std::size_t size() const noexcept { return items_.size(); }

  std::size_t capacity() const noexcept { return items_.capacity(); }

  bool matches(const Dataset& ds) const noexcept {
    return n_objects_ == ds.objects.size() && start_day_ == ds.config.start_day &&
           n_days_ == ds.config.n_days;
  }

  std::span<const DayAccessItem> accesses_on(std::int64_t day) const noexcept {
    if (items_.empty() || day < start_day_) {
      return {};
    }
    const std::int64_t offset = day - start_day_;
    if (offset >= n_days_) {
      return {};
    }
    const auto idx = static_cast<std::size_t>(offset);
    return {items_.data() + day_offsets_[idx], day_offsets_[idx + 1] - day_offsets_[idx]};
  }

 private:
  friend Result<PreprocessedDataset> preprocess(const Dataset& ds);

  std::int64_t start_day_ = 0;
  std::int64_t n_days_ = 0;
  std::size_t n_objects_ = 0;
  std::vector<std::size_t> day_offsets_;
  std::vector<DayAccessItem> items_;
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

// Indexes all in-window dataset access records by day while preserving dataset order.
Result<PreprocessedDataset> preprocess(const Dataset& ds);

// Runs full day-by-day simulation for a single candidate.
// When `pre` is null, preprocesses `ds` once for the call.
Result<RunCandidateOutput> run_candidate(const Dataset& ds, const PreprocessedDataset* pre,
                                         const SimulationConfig& cfg, const Candidate& cand);

// Runs full day-by-day simulation for a batch of candidates sharing one preprocessed dataset.
Result<FullSimulationOutput> run_full_simulation(const Dataset& ds, const SimulationConfig& cfg,
                                                 std::span<const Candidate> candidates);

// Builds the deduplicated candidate list with the baseline first (keeping its
// min_object_size_bytes) followed by each unique top_k candidate with min_object_size_bytes = 0.
std::vector<Candidate> build_candidate_list(const Policy& base, std::span<const CandidateA> top_k);

// Replays the baseline and sweep winners in both simulators and optionally writes full.json.
Result<FullData> execute_simulate(const Experiment& exp, const Dataset& data,
                                  const CostModel& model, const Policy& policy, Windows windows,
                                  const SweepData& sweep, const OPTData& opt,
                                  const std::map<std::string, std::string>& labels,
                                  const SizeCategory& category,
                                  const std::filesystem::path& out_path = {});

}  // namespace tiering::algo
