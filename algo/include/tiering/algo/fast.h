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
#include "tiering/policy.h"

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
bool better(const CandidateB& a, const CandidateB& b);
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

struct TransitionPair {
  std::size_t previous, current;
  bool initial;
  std::size_t price_offset;
};

struct Costs {
  double storage = 0, access = 0, latency = 0;
};

struct AlphaWindowTable {
  std::vector<std::string> tiers;
  std::size_t initial = 0;
  Costs constant;
  double constant_reads = 0;
  std::vector<double> constant_cold;
  // Tier-major, with an extra leading zero per row for half-open range sums.
  std::vector<Costs> prefix;
  std::vector<double> reads;
  std::vector<std::int64_t> counts;
  // One axis per threshold for two or three tiers. Wider policies index
  // one flat move matrix per object size via TransitionPair::price_offset.
  std::vector<double> moves;
  std::vector<TransitionPair> pairs;
  std::int64_t n_pairs = 0;

  // Supply one descending grid index per tier boundary.
  WindowMetrics evaluate_window(std::span<const std::size_t> indices) const;
};

struct AlphaTables {
  AlphaWindowTable train, test;
  double alpha;
  std::int64_t minimum;
  std::vector<double> grid;
};

Result<AlphaTables> build_alpha_tables(const Dataset& data, const CostModel& model,
                                       std::span<const std::string> tiers, std::size_t initial,
                                       double alpha, std::span<const double> grid,
                                       std::int64_t minimum, Windows windows,
                                       std::int64_t max_records);

Result<std::vector<double>> build_theta_grid(const ThetaGridConfig& config, const Policy& policy);
Result<OutOfRangeStats> count_out_of_range(const Dataset& data, double alpha, double min,
                                           double max, std::int64_t minimum, Windows windows);

struct DescentResult {
  std::vector<CandidateA> candidates;
  CDStats stats;
};

Result<DescentResult> coordinate_descent(const AlphaTables& tables, CDConfig config,
                                         std::span<const std::size_t> base,
                                         const ResolvedObjective& objective);

// Returns the category-independent v2 result. The command adds the v3 category before writing.
Result<SweepData> sweep(const Dataset& data, const CostModel& model, const Policy& policy,
                        std::size_t initial, Windows windows, std::span<const double> grid,
                        const Experiment& exp, const OPTData* opt = nullptr);
}  // namespace tiering::algo::fast
