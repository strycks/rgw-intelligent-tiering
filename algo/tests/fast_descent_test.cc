// SPDX-License-Identifier: LGPL-2.1-or-later
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <numeric>
#include <random>
#include <string>
#include <vector>

#include "fast_search.h"
#include "test_oracle.h"
#include "tiering/algo/aggregate.h"
#include "tiering/algo/artifact.h"
#include "tiering/algo/cost.h"
#include "tiering/algo/fast.h"

namespace tiering::algo::fast {
namespace {
std::mt19937_64 make_rng(std::uint64_t seed, std::uint64_t stream) {
  std::seed_seq seq{
      static_cast<std::uint32_t>(seed),
      static_cast<std::uint32_t>(seed >> 32),
      static_cast<std::uint32_t>(stream),
      static_cast<std::uint32_t>(stream >> 32),
  };
  return std::mt19937_64(seq);
}

Dataset random_dataset(std::uint64_t seed, std::uint64_t stream, int days) {
  auto rng = make_rng(seed, stream);
  std::uniform_int_distribution<std::uint32_t> count_dist(0, 5);
  Dataset data;
  for (int i = 0; i < 10; ++i) {
    Object obj{std::to_string(i), i, {}, 0, days, 1048576, {}};
    for (int day = 0; day < days; ++day) {
      obj.accesses.push_back({day, count_dist(rng)});
    }
    data.objects.push_back(obj);
  }
  return data;
}

TEST(Descent, RestartsImproveOrPreserveCostAndMatchOracle) {
  auto model = load_cost_model(TIERING_ALGO_FIXTURE_DIR "/fast_cost.json").value();
  const std::vector<std::string> tiers{"T0", "T1", "T2", "T3"};
  const std::array grid{.1, .2, .5, 1., 2., 5., 10.};
  auto data = random_dataset(1212, 3434, 20);
  auto tables =
      build_alpha_tables(data, model, tiers, 0, .3, grid, 0, {0, 0, 10, 20}, 100000).value();
  const std::vector<std::size_t> base{5, 3, 1};
  for (int restarts : {1, 3}) {
    for (int rounds : {1, 5}) {
      auto result = coordinate_descent(tables, {restarts, rounds, 42}, base, {});
      ASSERT_TRUE(result);
      auto rng = make_rng(42, std::bit_cast<std::uint64_t>(.3));
      std::vector<std::size_t> perm(grid.size());
      auto k = base;
      std::vector<CandidateA> expected;
      for (int r = 0; r < restarts; ++r) {
        if (r) {
          std::iota(perm.begin(), perm.end(), std::size_t{0});
          std::shuffle(perm.begin(), perm.end(), rng);
          for (std::size_t i = 0; i < k.size(); ++i) {
            k[i] = perm[i];
          }
          std::sort(k.begin(), k.end(), std::greater<>());
        }
        auto single = coordinate_descent(tables, {1, rounds, 42}, k, {}).value();
        ASSERT_EQ(single.candidates.size(), 1U);
        const auto& c = single.candidates.front();
        EXPECT_LE(c.train.total, tables.train.evaluate_window(k).total + 1e-9);
        if (std::find(expected.begin(), expected.end(), c) == expected.end()) {
          expected.push_back(c);
        }
      }
      EXPECT_EQ(result->candidates, expected);
      for (const auto& c : result->candidates) {
        EXPECT_GT(c.theta[0], c.theta[1]);
        EXPECT_GT(c.theta[1], c.theta[2]);
        EXPECT_NEAR(
            c.train.total,
            simulate_window_oracle(data, model, tiers, 0, .3, c.theta, 0, 0, 10).value().total,
            1e-9);
        EXPECT_NEAR(
            c.test.total,
            simulate_window_oracle(data, model, tiers, 0, .3, c.theta, 0, 10, 20).value().total,
            1e-9);
      }
    }
  }
}

TEST(Descent, ExhaustiveThreeTierMinimumBoundsSearch) {
  auto model = load_cost_model(TIERING_ALGO_EXAMPLE_DIR "/cost.aws-us-east-1.json").value();
  const std::vector<std::string> tiers{"STANDARD", "COLD", "GLACIER"};
  const std::array grid{.2, .5, 1., 2., 4.};
  auto tables = build_alpha_tables(random_dataset(987, 654, 15), model, tiers, 0, .3, grid, 0,
                                   {0, 0, 8, 15}, 100000)
                    .value();
  double minimum = std::numeric_limits<double>::infinity();
  for (std::size_t i = 1; i < grid.size(); ++i) {
    for (std::size_t j = 0; j < i; ++j) {
      minimum = std::min(minimum, tables.train.evaluate_window(std::array{i, j}).total);
    }
  }
  ASSERT_TRUE(std::isfinite(minimum));
  auto result = coordinate_descent(tables, {3, 5, 42}, std::vector<std::size_t>{4, 1}, {});
  ASSERT_TRUE(result);
  for (const auto& c : result->candidates) {
    EXPECT_GE(c.train.total, minimum);
  }
}

TEST(Descent, ReportsFiniteViolationsWhenLatencyIsImpossible) {
  auto model = load_cost_model(TIERING_ALGO_FIXTURE_DIR "/fast_cost.json").value();
  const std::vector<std::string> tiers{"T0", "T1", "T2", "T3"};
  auto tables = build_alpha_tables(random_dataset(55, 66, 20), model, tiers, 0, .3,
                                   std::array{.1, .2, .5, 1., 2., 5.}, 0, {0, 0, 10, 20}, 100000)
                    .value();
  auto result = coordinate_descent(tables, {3, 3, 123}, std::vector<std::size_t>{4, 2, 1},
                                   {"total_cost", {{"mean_latency_ms", "", 0, 1}}});
  ASSERT_TRUE(result);
  for (const auto& c : result->candidates) {
    EXPECT_FALSE(c.feasible);
    EXPECT_GT(c.violation, 0);
    EXPECT_TRUE(std::isfinite(c.violation));
  }
}

TEST(Descent, SkipsEmptySlicesForClampedBaseThresholds) {
  const std::vector<std::string> tiers{"T0", "T1", "T2", "T3"};
  auto tables =
      build_alpha_tables({}, {}, tiers, 0, .3, std::array{.1, .5, 1., 2.}, 0, {0, 0, 1, 2}, 100)
          .value();
  auto result = coordinate_descent(tables, {1, 1, 42}, std::vector<std::size_t>{3, 3, 2}, {});
  ASSERT_TRUE(result);
  EXPECT_EQ(result->stats.slice_builds, 1);
  EXPECT_EQ(result->candidates.front().theta, (std::vector<double>{2, 2, .1}));
  EXPECT_FALSE(coordinate_descent(tables, {1, 1, 42}, std::vector<std::size_t>{3, 1, 2}, {}));
}

TEST(Descent, SeedsRepeatAndShortGridsFail) {
  auto model = load_cost_model(TIERING_ALGO_FIXTURE_DIR "/fast_cost.json").value();
  const std::vector<std::string> tiers{"T0", "T1", "T2", "T3"};
  auto data = random_dataset(88, 99, 10);
  auto tables = build_alpha_tables(data, model, tiers, 0, .3, std::array{.1, .5, 1., 2.}, 0,
                                   {0, 0, 5, 10}, 100000)
                    .value();
  const std::vector<std::size_t> base{2, 1, 0};
  for (std::uint64_t seed : {101, 202, 303}) {
    auto a = coordinate_descent(tables, {3, 2, seed}, base, {}).value();
    auto b = coordinate_descent(tables, {3, 2, seed}, base, {}).value();
    EXPECT_EQ(a.candidates, b.candidates);
    for (const auto& c : a.candidates) {
      EXPECT_GT(c.theta[0], c.theta[1]);
      EXPECT_GT(c.theta[1], c.theta[2]);
    }
  }
  EXPECT_FALSE(coordinate_descent(tables, {0, 1, 1}, base, {}));
  tables.grid.resize(2);
  EXPECT_FALSE(coordinate_descent(tables, {1, 1, 1}, base, {}));
}

TEST(Descent, SlicesMatchFullMetricsAndVisitEachPairOnce) {
  auto model = load_cost_model(TIERING_ALGO_FIXTURE_DIR "/fast_cost.json").value();
  std::vector<std::string> tiers{"T0", "T1", "T2", "T3", "T4"};
  model.tiers["T4"] = model.tiers.at("T3");
  for (const auto& tier : tiers) {
    if (tier != "T4") {
      model.transitions.push_back({tier, "T4", "lifecycle", 999});
      model.transitions.push_back({"T4", tier, "lifecycle", 888});
    }
  }
  model.init_derived();
  const std::array grid{.1, .2, .4, .8, 1.6, 3.2, 6.4};
  for (std::size_t n : {5, 4}) {
    tiers.resize(n);
    for (const auto& from : tiers) {
      for (const auto& to : tiers) {
        if (from != to) {
          ASSERT_GT(model.move_cost(1048576, from, to), 0);
        }
      }
    }
    auto tables = build_alpha_tables(random_dataset(n, 9999, 15), model, tiers, 0, .3, grid, 0,
                                     {0, 0, 8, 15}, 100000)
                      .value();
    bool moved = false;
    std::vector<std::size_t> k;
    for (std::size_t j = 1; j < n; ++j) {
      k.push_back(grid.size() - 1 - j);
    }
    for (std::size_t p = 0; p < k.size(); ++p) {
      detail::TrainSlice slice(tables.train, k, p);
      auto trial = k;
      for (auto x = slice.begin_index(); x < slice.end_index(); ++x) {
        trial[p] = x;
        auto expected = tables.train.evaluate_window(trial);
        auto actual = slice.evaluate(x);
        moved = moved || expected.move > 0;
        EXPECT_NEAR(actual.total, expected.total, 1e-9);
        EXPECT_NEAR(actual.move, expected.move, 1e-9);
        EXPECT_NEAR(actual.mean_latency_ms, expected.mean_latency_ms, 1e-9);
        EXPECT_EQ(actual.cold_access_ratio, expected.cold_access_ratio);
      }
      k[p] = slice.begin_index();
    }
    EXPECT_TRUE(moved);
    auto result = coordinate_descent(tables, {2, 3, 555}, k, {}).value();
    EXPECT_GT(result.stats.slice_builds, 0);
    EXPECT_EQ(result.stats.pair_visits,
              result.stats.slice_builds * static_cast<std::int64_t>(tables.train.pairs.size()));
    EXPECT_EQ(result.stats.test_evals, static_cast<std::int64_t>(result.candidates.size()));
  }
}
}  // namespace
}  // namespace tiering::algo::fast
