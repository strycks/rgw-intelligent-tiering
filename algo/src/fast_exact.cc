// SPDX-License-Identifier: LGPL-2.1-or-later
#include <cstddef>
#include <cstdint>
#include <expected>
#include <map>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "fast_days.h"
#include "tiering/algo/aggregate.h"
#include "tiering/algo/artifact.h"
#include "tiering/algo/config.h"
#include "tiering/algo/cost.h"
#include "tiering/algo/fast.h"
#include "tiering/error.h"
#include "tiering/policy.h"

namespace tiering::algo::fast {

namespace {

class ExactWindow {
 public:
  ExactWindow(const Policy& policy, std::size_t initial)
      : policy_(policy),
        initial_(initial),
        cold_(policy.tiers.size() - 1),
        records_(policy.tiers.size()) {}

  void add(detail::Day day) {
    auto tier =
        day.constant ? initial_ : static_cast<std::size_t>(desired_tier(policy_, day.current));
    const auto& name = policy_.tiers[tier].storage_class;
    metrics_.storage += day.prices.storage[tier];
    metrics_.access += day.prices.access_cost(tier, day.count);
    reads_ += day.count;
    latency_ += static_cast<double>(day.count) * day.latency[tier];
    for (std::size_t j = 0; j < tier; ++j) {
      cold_[j] += day.count;
    }
    if (day.constant) {
      return;
    }
    ++records_[tier];
    ++total_;
    auto from =
        day.initial ? initial_ : static_cast<std::size_t>(desired_tier(policy_, day.previous));
    if (from != tier) {
      const auto& source = policy_.tiers[from].storage_class;
      metrics_.move += day.prices.move_cost(from, tier);
      ++transitions_[source + "->" + name];
    }
  }

  WindowMetrics finish() {
    metrics_.total = metrics_.storage + metrics_.access + metrics_.move;
    metrics_.cold_access_ratio.resize(cold_.size());
    if (reads_) {
      metrics_.mean_latency_ms = latency_ / static_cast<double>(reads_);
      for (std::size_t j = 0; j < cold_.size(); ++j) {
        metrics_.cold_access_ratio[j] = static_cast<double>(cold_[j]) / static_cast<double>(reads_);
      }
    }
    auto& fractions = metrics_.tier_fraction.emplace(records_.size());
    if (total_) {
      for (std::size_t j = 0; j < records_.size(); ++j) {
        fractions[j] = static_cast<double>(records_[j]) / static_cast<double>(total_);
      }
    }
    metrics_.transitions = std::move(transitions_);
    return std::move(metrics_);
  }

 private:
  const Policy& policy_;
  std::size_t initial_;
  std::vector<std::uint64_t> cold_, records_;
  std::uint64_t reads_ = 0, total_ = 0;
  double latency_ = 0;
  std::map<std::string, std::int64_t> transitions_;
  WindowMetrics metrics_;
};
}  // namespace

Result<Evaluation> evaluate(const Dataset& data, const CostModel& model,
                            std::span<const std::string> tiers, std::size_t initial, double alpha,
                            std::span<const double> theta, std::int64_t minimum, Windows windows) {
  if (initial >= tiers.size()) {
    return fail(ErrorKind::kInvalid, "invalid initial tier");
  }

  Policy policy;
  policy.ewma_alpha = alpha;
  for (std::size_t j = 0; j < tiers.size(); ++j) {
    policy.tiers.push_back({tiers[j], {}, j < theta.size() ? theta[j] : 0});
  }

  ExactWindow train(policy, initial), test(policy, initial);
  if (auto ok = detail::accumulate_days(data, model, tiers, alpha, minimum, windows,
                                        "evaluate ewma", train, test);
      !ok) {
    return std::unexpected(ok.error());
  }

  return Evaluation{train.finish(), test.finish()};
}

}  // namespace tiering::algo::fast
