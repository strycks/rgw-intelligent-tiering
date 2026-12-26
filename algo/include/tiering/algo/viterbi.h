// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "tiering/algo/aggregate.h"
#include "tiering/algo/artifact.h"
#include "tiering/algo/config.h"
#include "tiering/algo/cost.h"
#include "tiering/error.h"

namespace tiering::algo {

// DP costs and best predecessor tier index for a single day in traceback mode.
struct DPStep {
  std::int64_t day = 0;
  std::vector<double> costs;  // indexed by tier index
  std::vector<int> prev;      // best predecessor tier index
};

// Optimal cost components and transition count for a single object.
struct ViterbiObjectResult {
  double total_cost = 0.0;
  double storage_cost = 0.0;
  double access_cost = 0.0;
  double move_cost = 0.0;
  std::int64_t transitions = 0;
  std::vector<int> path;      // populated only by solve_object_path
  std::vector<DPStep> steps;  // populated only by solve_object_path
};

// Aggregate OPT metrics across all objects in a time window.
struct ViterbiResult {
  double total_cost = 0.0;
  double storage_cost = 0.0;
  double access_cost = 0.0;
  double move_cost = 0.0;
  std::int64_t transitions = 0;
};

// Runs Viterbi DP for a single object over [window_start, window_end) in summary mode.
// Accumulates component costs along the winning recursion branch.
ViterbiObjectResult solve_object(const Object& obj, const CostModel& cm,
                                 std::span<const std::string> tiers, std::int64_t window_start,
                                 std::int64_t window_end, int initial_tier_idx, bool free_start);

// Runs Viterbi DP in traceback mode, returning summary metrics and the optimal tier sequence.
// Sums component costs in day order along the traced path, matching the reference behavior.
std::pair<ViterbiObjectResult, std::vector<int>> solve_object_path(
    const Object& obj, const CostModel& cm, std::span<const std::string> tiers,
    std::int64_t window_start, std::int64_t window_end, int initial_tier_idx, bool free_start);

// Computes total OPT across all objects in a dataset for [window_start, window_end).
// Objects created strictly before window_start receive a free initial tier choice.
ViterbiResult solve_dataset(const Dataset& ds, const CostModel& cm,
                            std::span<const std::string> tiers, std::int64_t window_start,
                            std::int64_t window_end, int initial_tier_idx);

// Computes train, test, and full OPT summaries and writes opt.json when out_path is non-empty.
Result<OPTData> compute_opt_summary(const Dataset& ds, const CostModel& cm,
                                    std::span<const std::string> tiers, int initial_tier_idx,
                                    const std::string& initial_tier_name, const Windows& windows,
                                    const std::filesystem::path& out_path = {});

}  // namespace tiering::algo
