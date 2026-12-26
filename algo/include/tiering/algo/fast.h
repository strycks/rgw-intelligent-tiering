// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "tiering/algo/aggregate.h"
#include "tiering/algo/artifact.h"
#include "tiering/algo/config.h"
#include "tiering/algo/cost.h"
#include "tiering/error.h"

namespace tiering::algo::fast {

class Neumaier {
 public:
  void add(double value);
  double value() const { return sum_ + correction_; }

 private:
  double sum_ = 0;
  double correction_ = 0;
};

// The grid is positive and increasing. Candidate indices are strictly decreasing.
std::size_t bucket_of(double score, std::span<const double> grid);
std::size_t tier_of_bucket(std::size_t bucket, std::span<const std::size_t> indices);
bool better(const CandidateA& a, const CandidateA& b);
std::pair<bool, double> check_feasibility(const ResolvedObjective& objective,
                                          const WindowMetrics& metrics);

struct Record {
  double score;
  std::uint32_t count;
  std::int64_t size_bytes;
  std::int32_t obj_index;
  std::int64_t day;
};
struct TransitionRecord {
  int from_tier_idx;
  double score_prev, score_cur;
  std::int64_t size_bytes;
  std::int32_t obj_index;
  std::int64_t day;
};
struct ReplayWindow {
  std::vector<Record> records;
  std::vector<TransitionRecord> transitions;
};
struct Replay {
  ReplayWindow train, test;
};
Replay replay_object_alpha(const Object& object, double alpha, Windows windows,
                           std::int64_t minimum);

struct Evaluation {
  WindowMetrics train, test;
};
Result<Evaluation> evaluate(const Dataset& data, const CostModel& model,
                            std::span<const std::string> tiers, std::size_t initial, double alpha,
                            std::span<const double> theta, std::int64_t minimum, Windows windows);
}  // namespace tiering::algo::fast
