// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <vector>

#include "tiering/algo/aggregate.h"
#include "tiering/algo/artifact.h"
#include "tiering/algo/config.h"
#include "tiering/algo/cost.h"
#include "tiering/error.h"

namespace tiering::algo {

inline constexpr std::array<std::int64_t, 2> kDefaultIdleDays{30, 90};
inline constexpr std::int64_t kDefaultMinObjectSizeBytes = 131072;

struct RecencyConfig {
  std::vector<std::int64_t> idle_days;
  std::int64_t min_object_size_bytes = 0;

  bool operator==(const RecencyConfig&) const = default;
};

struct RecencyResult {
  WindowMetrics train;
  WindowMetrics test;
  std::map<std::string, std::int64_t> transitions;
  std::vector<double> final_tier_fraction;
  std::map<std::string, ClassWindowMetrics> by_class;
};

// Validates idle_days length, bounds [2, 36500], strict ordering, and non-negative min size.
Result<void> validate_recency_config(const RecencyConfig& cfg, int n_tiers);

// Returns the target tier index for an object idle for `idle` days.
int recency_desired_tier(std::int64_t idle, std::span<const std::int64_t> idle_days) noexcept;

// Runs the fixed recency baseline replay over [windows.train_start, windows.end).
// Moves are decided before counting day accesses, never on the creation day, and never for objects
// smaller than cfg.min_object_size_bytes. Moves outside both windows count only in transitions.
Result<RecencyResult> run_recency(const Dataset& ds, const CostModel& cm,
                                  std::span<const std::string> tiers, int initial_tier_idx,
                                  const RecencyConfig& cfg, const Windows& windows);

}  // namespace tiering::algo
