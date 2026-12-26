// SPDX-License-Identifier: LGPL-2.1-or-later
#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <random>
#include <string>
#include <vector>

#include "test_oracle.h"
#include "tiering/algo/aggregate.h"
#include "tiering/algo/artifact.h"
#include "tiering/algo/config.h"
#include "tiering/algo/cost.h"
#include "tiering/algo/fast.h"
#include "tiering/ewma.h"

namespace tiering::algo::fast {

namespace {

TEST(Fast, RejectsExcessRecordsBeforeReplay) {
  Dataset data;
  data.objects.push_back({"large", 0, "", 1, 12, 10, {}});
  data.objects.push_back({"small", 1, "", 0, 12, 9, {}});
  const std::vector<std::string> tiers{"T0", "T1"};
  const std::array grid{.1, .5};
  Windows windows{0, 3, 6, 10};
  // Invalid alpha would fail on the first day if construction started.
  auto result = build_alpha_tables(data, CostModel{}, tiers, 0, 1, grid, 10, windows, 5);
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error().message, "max_records exceeded (alpha=1): count 14 > limit 5");
  auto model = load_cost_model(TIERING_ALGO_FIXTURE_DIR "/fast_cost.json");
  ASSERT_TRUE(model);
  EXPECT_TRUE(build_alpha_tables(data, *model, tiers, 0, .3, grid, 10, windows, 14));
  auto exceeded = build_alpha_tables(data, *model, tiers, 0, 1e-7, grid, 10, windows, 13);
  ASSERT_FALSE(exceeded);
  EXPECT_EQ(exceeded.error().message, "max_records exceeded (alpha=1e-07): count 14 > limit 13");
}

TEST(Fast, UnlimitedBuildSkipsRecordCounting) {
  const auto end = std::numeric_limits<std::int64_t>::max();
  Dataset data;
  data.objects = {{"a", 0, "", 0, end, 10, {}}, {"b", 1, "", 0, end, 10, {}}};
  const std::vector<std::string> tiers{"T0", "T1"};
  // Counting both lifetimes would overflow. Invalid alpha stops replay on day zero.
  for (int limit : {0, -1}) {
    auto result = build_alpha_tables(data, CostModel{}, tiers, 0, 1, std::array{1.}, 0,
                                     {0, 0, 5, end}, limit);
    ASSERT_FALSE(result);
    EXPECT_TRUE(result.error().message.starts_with("ewma update obj a day 0:"));
  }
}

TEST(Fast, CountsLongLifetimesWithoutWrapping) {
  Dataset data;
  const auto end = std::numeric_limits<std::int64_t>::max();
  data.objects.push_back({"large", 0, "", 0, end, 10, {}});
  const std::vector<std::string> tiers{"T0", "T1"};
  auto result =
      build_alpha_tables(data, CostModel{}, tiers, 0, .3, std::array{1.}, 0, {0, 0, 5, end}, 5);
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error().message,
            "max_records exceeded (alpha=0.3): count 18446744073709551612 > limit 5");
}

TEST(Fast, EmptyDatasetHasZeroCostsAndFractionsInBothWindows) {
  const std::vector<std::string> tiers{"HOT", "COLD"};
  const std::array grid{1.};
  const Windows windows{0, 1, 3, 5};
  auto exact = evaluate({}, {}, tiers, 1, .5, grid, 0, windows);
  auto tables = build_alpha_tables({}, {}, tiers, 1, .5, grid, 0, windows, 0);
  ASSERT_TRUE(exact);
  ASSERT_TRUE(tables);
  WindowMetrics expected;
  expected.cold_access_ratio.resize(1);
  expected.tier_fraction = std::vector<double>{0, 0};
  const std::array<std::size_t, 1> indices{0};
  EXPECT_EQ(tables->train.evaluate_window(indices), expected);
  EXPECT_EQ(tables->test.evaluate_window(indices), expected);
  expected.transitions.emplace();
  EXPECT_EQ(exact->train, expected);
  EXPECT_EQ(exact->test, expected);
}

TEST(Fast, TableRetainsTwoOneByteChargesAfterLargeObject) {
  auto model = load_cost_model(TIERING_ALGO_FIXTURE_DIR "/cost.note-example.json");
  ASSERT_TRUE(model);
  const std::vector<std::string> tiers{"HOT", "COLD"};
  // Cold storage costs one unit per GiB. At 2^53 bytes each extra byte
  // contributes half an ulp, so rounding each addition loses both charges.
  const std::int64_t large = std::int64_t{1} << 53;
  Dataset data;
  data.objects = {
      {"large", 0, "", 0, 2, large, {}}, {"a", 1, "", 0, 2, 1, {}}, {"b", 2, "", 0, 2, 1, {}}};
  auto tables = build_alpha_tables(data, *model, tiers, 1, .5, std::array{1.}, 0, {0, 1, 2, 3}, 0);
  ASSERT_TRUE(tables);
  auto metrics = tables->train.evaluate_window(std::array<std::size_t, 1>{0});
  EXPECT_EQ(metrics.storage, static_cast<double>(large + 2) / kGiBBytes);
}

TEST(Fast, SmallObjectsPayOnlyInitialTierCosts) {
  auto model = load_cost_model(TIERING_ALGO_EXAMPLE_DIR "/cost.aws-us-east-1.json");
  ASSERT_TRUE(model);
  Dataset data;
  data.objects.push_back({"small", 0, "", 0, 10, 65536, {{0, 1}, {1, 1}}});
  const std::vector<std::string> tiers{"STANDARD", "COLD", "GLACIER"};
  const std::array grid{.5, 1., 2.};
  Windows windows{0, 0, 5, 10};
  for (std::size_t initial = 0; initial < tiers.size(); ++initial) {
    auto tables = build_alpha_tables(data, *model, tiers, initial, .3, grid, 1048576, windows, 1);
    ASSERT_TRUE(tables);
    for (std::size_t i = 1; i < grid.size(); ++i) {
      for (std::size_t j = 0; j < i; ++j) {
        auto exact = evaluate(data, *model, tiers, initial, .3, std::array{grid[i], grid[j]},
                              1048576, windows);
        ASSERT_TRUE(exact);
        auto train = tables->train.evaluate_window(std::array{i, j});
        EXPECT_EQ(train.move, 0);
        EXPECT_GT(train.total, 0);
        EXPECT_EQ(train.total, exact->train.total);
        EXPECT_EQ(train.tier_fraction, std::vector<double>(3));
        EXPECT_EQ(tables->test.evaluate_window(std::array{i, j}).total, exact->test.total);
      }
    }
  }
}

TEST(Fast, CountsInitialPairsAndBucketChanges) {
  auto model = load_cost_model(TIERING_ALGO_FIXTURE_DIR "/fast_cost.json");
  ASSERT_TRUE(model);
  const std::array grid{.1, .5, 1., 2., 4.};
  std::mt19937 rng(12345);
  for (std::size_t n = 2; n <= 4; ++n) {
    std::vector<std::string> tiers{"T0", "T1", "T2", "T3"};
    tiers.resize(n);
    for (int warmup : {0, 3}) {
      for (int trial = 0; trial < 10; ++trial) {
        Dataset data;
        data.objects.resize(30);
        std::int64_t train = 0, test = 0;
        for (auto& obj : data.objects) {
          obj.size = 1048576;
          obj.end_day = 15;
          double score = 0;
          std::size_t previous = 0;
          for (int day = 0; day < 15; ++day) {
            auto current = bucket_of(score, grid);
            if (day >= warmup && (day == 1 || (day > 1 && previous != current))) {
              ++(day < 9 ? train : test);
            }
            previous = current;
            auto count = static_cast<std::uint32_t>(rng() % 6);
            obj.accesses.push_back({day, count});
            score = ewma_update(score, count, 1, .3).value();
          }
        }
        auto tables =
            build_alpha_tables(data, *model, tiers, 0, .3, grid, 0, {0, warmup, 9, 15}, 100000);
        ASSERT_TRUE(tables);
        EXPECT_GT(train, 0);
        EXPECT_EQ(tables->train.n_pairs, train);
        EXPECT_EQ(tables->test.n_pairs, test);
        EXPECT_EQ(tables->train.pairs.size(), n == 4 ? train : 0);
        EXPECT_EQ(tables->test.pairs.size(), n == 4 ? test : 0);
      }
    }
  }
}

void check_grid(const CostModel& model, const std::vector<std::string>& tiers,
                const std::vector<double>& grid, double alpha, Windows windows, std::size_t objects,
                int trials, bool alternate_warmup) {
  std::mt19937 rng(42);
  for (int trial = 0; trial < trials; ++trial) {
    SCOPED_TRACE(trial);
    const auto initial = static_cast<std::size_t>(trial) % tiers.size();
    if (alternate_warmup) {
      windows.train_start = trial % 2 == 0 ? 0 : 3;
    }
    const auto minimum = alternate_warmup && trial % 2 == 1 ? 1048576 : 0;
    Dataset data;
    data.objects.resize(objects);
    for (auto& obj : data.objects) {
      obj.size = 1048576;
      obj.end_day = windows.end;
      for (int day = 0; day < obj.end_day; ++day) {
        if (day == 0 || rng() % 5 < 2) {
          obj.accesses.push_back({day, static_cast<std::uint32_t>(1 + rng() % 5)});
        }
      }
    }
    auto tables =
        build_alpha_tables(data, model, tiers, initial, alpha, grid, minimum, windows, 100000);
    ASSERT_TRUE(tables);
    auto check = [&](const std::vector<std::size_t>& indices) {
      std::vector<double> theta;
      theta.reserve(indices.size());
      for (auto index : indices) {
        theta.push_back(grid[index]);
      }
      auto exact = evaluate(data, model, tiers, initial, alpha, theta, minimum, windows);
      ASSERT_TRUE(exact);
      auto compare = [&](const AlphaWindowTable& table, const WindowMetrics& candidate,
                         std::int64_t start, std::int64_t end) {
        auto oracle = simulate_window_oracle(data, model, tiers, static_cast<int>(initial), alpha,
                                             theta, minimum, start, end);
        ASSERT_TRUE(oracle);
        EXPECT_EQ(candidate, *oracle);
        auto metrics = table.evaluate_window(indices);
        EXPECT_NEAR(metrics.total, oracle->total, 1e-9 * oracle->total);
        EXPECT_NEAR(metrics.move, oracle->move, 1e-9);
        EXPECT_EQ(metrics.cold_access_ratio, oracle->cold_access_ratio);
        EXPECT_EQ(metrics.mean_latency_ms, oracle->mean_latency_ms);
        EXPECT_EQ(metrics.tier_fraction, oracle->tier_fraction);
        EXPECT_EQ(table.counts.back(),
                  static_cast<std::int64_t>(objects) * (end - (start == 0 ? 1 : start)));
      };
      compare(tables->train, exact->train, windows.train_start, windows.split);
      compare(tables->test, exact->test, windows.split, windows.end);
    };
    for (std::size_t i = 0; i < grid.size(); ++i) {
      if (tiers.size() == 2) {
        check({i});
      } else {
        for (std::size_t j = 0; j < i; ++j) {
          check({i, j});
        }
      }
    }
  }
}

TEST(Fast, TwoTierCostsAndMovesMatchOracleAcrossGrid) {
  auto model = load_cost_model(TIERING_ALGO_FIXTURE_DIR "/cost.note-example.json");
  ASSERT_TRUE(model);
  for (double alpha : {.2, .6}) {
    check_grid(*model, {"HOT", "COLD"}, {.1, .25, .5, 1., 2., 5.}, alpha, {0, 0, 8, 15}, 10, 50,
               true);
  }
  check_grid(*model, {"HOT", "COLD"}, {.05, .1, .2, .5, 1., 2., 4.}, .4, {0, 0, 8, 15}, 10, 10,
             false);
}

TEST(Fast, ThreeTierCostsAndAccessMetricsMatchOracleForEveryThresholdPair) {
  auto model = load_cost_model(TIERING_ALGO_EXAMPLE_DIR "/cost.aws-us-east-1.json");
  ASSERT_TRUE(model);
  const std::vector<std::string> tiers{"STANDARD", "COLD", "GLACIER"};
  check_grid(*model, tiers, {.1, .5, 1., 2., 4.}, .25, {0, 2, 8, 15}, 8, 10, false);
  check_grid(*model, tiers, {.25, .5, 1., 2., 4.}, .3, {0, 0, 10, 20}, 15, 5, false);
}
}  // namespace
}  // namespace tiering::algo::fast
