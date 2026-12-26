// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/algo/fast.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <unordered_map>
#include <utility>

#include "tiering/algo/aggregate.h"
#include "tiering/algo/artifact.h"
#include "tiering/algo/config.h"
#include "tiering/ewma.h"

namespace tiering::algo::fast {

void Neumaier::add(double value) {
  const double next = sum_ + value;
  correction_ += std::abs(sum_) >= std::abs(value) ? (sum_ - next) + value : (value - next) + sum_;
  sum_ = next;
}

std::size_t bucket_of(double score, std::span<const double> grid) {
  return static_cast<std::size_t>(std::upper_bound(grid.begin(), grid.end(), score) - grid.begin());
}

std::size_t tier_of_bucket(std::size_t bucket, std::span<const std::size_t> indices) {
  for (std::size_t j = 0; j < indices.size(); ++j) {
    if (bucket > indices[j]) {
      return j;
    }
  }
  return indices.size();
}

namespace {

template <typename Candidate>
bool candidate_better(const Candidate& a, const Candidate& b) noexcept {
  if (a.feasible != b.feasible) {
    return a.feasible;
  }
  if (!a.feasible && a.violation != b.violation) {
    return a.violation < b.violation;
  }
  if (a.train.total != b.train.total) {
    return a.train.total < b.train.total;
  }
  if (a.alpha != b.alpha) {
    return a.alpha < b.alpha;
  }
  for (std::size_t j = 0; j < std::min(a.theta.size(), b.theta.size()); ++j) {
    if (a.theta[j] != b.theta[j]) {
      return a.theta[j] < b.theta[j];
    }
  }
  return a.min_object_size_bytes < b.min_object_size_bytes;
}

}  // namespace

bool better(const CandidateA& a, const CandidateA& b) { return candidate_better(a, b); }

bool better(const CandidateB& a, const CandidateB& b) { return candidate_better(a, b); }

std::pair<bool, double> check_feasibility(const ResolvedObjective& objective,
                                          const WindowMetrics& metrics) {
  bool feasible = true;
  double violation = 0;
  for (const auto& c : objective.constraints) {
    double value = 0;
    if (c.metric == "cold_access_ratio" && c.tier_from_idx > 0 &&
        std::cmp_less_equal(c.tier_from_idx, metrics.cold_access_ratio.size())) {
      value = metrics.cold_access_ratio[static_cast<std::size_t>(c.tier_from_idx - 1)];
    } else if (c.metric == "mean_latency_ms") {
      value = metrics.mean_latency_ms;
    }
    if (value > c.max) {
      feasible = false;
      violation += value / c.max - 1;
    }
  }
  return {feasible, violation};
}

Replay replay_object_alpha(const Object& object, double alpha, Windows windows,
                           std::int64_t minimum) {
  Replay result;
  if (object.size < minimum) {
    return result;
  }
  std::unordered_map<std::int64_t, std::uint32_t> counts;
  for (auto access : object.accesses) {
    counts[access.day] = access.count;
  }
  double score = 0;
  for (auto day = object.create_day; day < std::min(object.end_day, windows.end); ++day) {
    const auto count = counts.contains(day) ? counts.at(day) : 0U;
    const auto prev = score;
    score = ewma_update(prev, count, 1, alpha).value_or(prev);
    if (day == object.create_day || day < windows.train_start) {
      continue;
    }
    auto& window = day < windows.split ? result.train : result.test;
    window.records.push_back({prev, count, object.size, object.index, day});
    // Replay reports the score after today's reads except on the initial transition.
    const bool initial = day == object.create_day + 1;
    window.transitions.push_back(
        {initial ? 0 : -1, prev, initial ? prev : score, object.size, object.index, day});
  }
  return result;
}

}  // namespace tiering::algo::fast
