// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once
#include <cstddef>
#include <span>
#include <vector>

#include "tiering/algo/artifact.h"
#include "tiering/algo/config.h"
#include "tiering/algo/fast.h"

namespace tiering::algo::fast::detail {

// Compare training metrics first. Materialize thresholds, ID and test costs only for winners.
CandidateA score_train(const AlphaTables& tables, const ResolvedObjective& objective,
                       WindowMetrics train);
void complete_candidate(CandidateA& candidate, const AlphaTables& tables,
                        std::span<const std::size_t> indices, const ResolvedObjective& objective);

// Only the two tiers adjacent to the moving boundary change their day costs.
class TrainSlice {
 public:
  TrainSlice(const AlphaWindowTable& table, std::span<const std::size_t> indices,
             std::size_t coordinate);

  std::size_t begin_index() const { return lo_; }

  std::size_t end_index() const { return end_; }

  WindowMetrics evaluate(std::size_t x) const;

 private:
  const AlphaWindowTable& table_;
  std::size_t p_, lo_, end_;
  Costs fixed_;
  std::vector<double> moves_, cold_;
};
}  // namespace tiering::algo::fast::detail
