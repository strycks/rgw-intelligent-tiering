// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/algo/fast.h"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <random>
#include <utility>
#include <vector>

#include "tiering/algo/aggregate.h"
#include "tiering/algo/artifact.h"
#include "tiering/algo/config.h"
#include "tiering/ewma.h"
#include "tiering/policy.h"

namespace tiering::algo::fast {

namespace {

TEST(Fast, PreservesSmallTermsAcrossCancellation) {
  Neumaier sum;
  for (double term : {1., 1e20, 2., -1e20}) {
    sum.add(term);
  }
  EXPECT_EQ(sum.value(), 3);
}

TEST(Fast, EqualitySelectsHotterTier) {
  Policy policy;
  policy.tiers = {{"HOT", {}, 1}, {"COLD", {}, 0}};
  EXPECT_EQ(desired_tier(policy, 1), 0);
  const std::array grid{0.5, 1., 2.};
  EXPECT_EQ(bucket_of(0, grid), 0U);
  EXPECT_EQ(tier_of_bucket(bucket_of(1, grid), std::array<std::size_t, 1>{1}), 0U);
}

TEST(Fast, ReplaysDailyScoresBeforeReads) {
  std::mt19937 rng(1234);
  for (int i = 0; i < 200; ++i) {
    Object obj;
    obj.index = i;
    obj.end_day = 5 + static_cast<std::int64_t>(rng() % 25);
    obj.size = 4096;
    double alpha = std::uniform_real_distribution<>(.01, .99)(rng);
    std::vector<double> scores{0};
    for (int day = 0; day < obj.end_day; ++day) {
      std::uint32_t count = 0;
      if (day == 0 || rng() % 5 < 2) {
        count = static_cast<std::uint32_t>(1 + rng() % (day == 0 ? 5 : 10));
        obj.accesses.push_back({day, count});
      }
      scores.push_back(ewma_update(scores.back(), count, 1, alpha).value());
    }
    auto result = replay_object_alpha(obj, alpha, {0, 0, obj.end_day, obj.end_day}, 4096);
    ASSERT_EQ(result.train.records.size(), obj.end_day - 1);
    for (auto record : result.train.records) {
      EXPECT_EQ(record.score, scores.at(record.day));
    }
  }
}

TEST(Fast, IdleDaysMatchLazyDecay) {
  std::mt19937 rng(999);
  for (int i = 0; i < 100; ++i) {
    double alpha = std::uniform_real_distribution<>(.01, .91)(rng);
    double start = std::uniform_real_distribution<>(1, 101)(rng);
    auto gap = 2 + static_cast<int>(rng() % 30);
    double daily = start;
    for (int j = 0; j < gap; ++j) {
      daily = ewma_update(daily, 0, 1, alpha).value();
    }
    EXPECT_NEAR(daily, ewma_update(start, 0, gap, alpha).value(), daily * 1e-12);
  }
}

TEST(Fast, CarriesScoreAcrossSplit) {
  Object obj{"obj", 1, "", 0, 20, 4096, {{0, 1}, {9, 4}, {10, 2}}};
  auto split = replay_object_alpha(obj, .4, {0, 0, 10, 20}, 0);
  auto full = replay_object_alpha(obj, .4, {0, 0, 20, 20}, 0);
  ASSERT_EQ(split.train.records.size(), 9U);
  ASSERT_EQ(split.test.records.size(), 10U);
  EXPECT_GT(split.test.records.front().score, 0);
  EXPECT_EQ(split.test.records.front().score, full.train.records.at(9).score);
  EXPECT_EQ(split.train.transitions.at(0).score_cur, .4);
  EXPECT_EQ(split.test.transitions.at(0).score_cur, full.train.records.at(10).score);
  EXPECT_TRUE(replay_object_alpha(obj, .4, {0, 0, 10, 20}, 4097).train.records.empty());
}

TEST(Fast, AccumulatesRelativeConstraintExcess) {
  ResolvedObjective objective{"total_cost",
                              {{"cold_access_ratio", "", 2, .25}, {"mean_latency_ms", "", 0, 5}}};
  WindowMetrics metrics;
  metrics.cold_access_ratio = {1, .25};
  metrics.mean_latency_ms = 5;
  EXPECT_EQ(check_feasibility(objective, metrics), std::make_pair(true, 0.));
  metrics.cold_access_ratio.back() = .5;
  metrics.mean_latency_ms = 15;
  EXPECT_EQ(check_feasibility(objective, metrics), std::make_pair(false, 3.));
}

TEST(Fast, OrdersCandidatesByFeasibilityCostAndConservatism) {
  auto candidate = [](double alpha, std::vector<double> theta = {}, double cost = 10,
                      double violation = 0, int minimum = 0) {
    CandidateA c;
    c.feasible = violation == 0;
    c.violation = violation;
    c.alpha = alpha;
    c.theta = std::move(theta);
    c.train.total = cost;
    c.min_object_size_bytes = minimum;
    return c;
  };
  auto prefer = [](const CandidateA& a, const CandidateA& b) {
    EXPECT_TRUE(better(a, b));
    EXPECT_FALSE(better(b, a));
  };
  prefer(candidate(.5), candidate(.1, {}, 11));
  prefer(candidate(.1, {.5, .2}), candidate(.5, {.5, .2}));
  prefer(candidate(.1, {.4, .3}), candidate(.1, {.5, .1}));
  prefer(candidate(.1, {.5, .1}), candidate(.1, {.5, .2}));
  prefer(candidate(.1, {}, 10, 1), candidate(.5, {}, 10, 1));
  auto a = candidate(.1, {.5, .2});
  prefer(a, candidate(.1, {.5, .2}, 10, 0, 4096));
  prefer(candidate(.9, {}, 20), candidate(.01, {}, 1, .1));
  EXPECT_FALSE(better(a, a));
  prefer(candidate(.9, {}, 20, 1), candidate(.1, {}, 10, 2));
  prefer(candidate(.9, {}, 10, 1), candidate(.1, {}, 20, 1));
}

}  // namespace
}  // namespace tiering::algo::fast
