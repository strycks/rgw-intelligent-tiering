// SPDX-License-Identifier: LGPL-2.1-or-later
#include <gtest/gtest.h>

#include <bit>
#include <cstddef>
#include <cstdint>
#include <format>
#include <fstream>
#include <istream>
#include <map>
#include <string>
#include <vector>

#include "test_oracle.h"
#include "tiering/algo/aggregate.h"
#include "tiering/algo/artifact.h"
#include "tiering/algo/config.h"
#include "tiering/algo/cost.h"
#include "tiering/algo/fast.h"

namespace tiering::algo::fast {

namespace {

double read_hex(std::istream& input) {
  std::string token;
  input >> token;
  return std::stod(token);
}

void check_metrics(std::istream& input, const WindowMetrics& actual,
                   const std::vector<std::string>& tiers) {
  auto check = [&](double value) {
    EXPECT_EQ(std::bit_cast<std::uint64_t>(value), std::bit_cast<std::uint64_t>(read_hex(input)));
  };
  for (double value :
       {actual.total, actual.storage, actual.access, actual.move, actual.mean_latency_ms}) {
    check(value);
  }
  ASSERT_EQ(actual.cold_access_ratio.size(), tiers.size() - 1);
  for (double value : actual.cold_access_ratio) {
    check(value);
  }
  if (!actual.tier_fraction) {
    FAIL() << "missing tier fractions";
  }
  ASSERT_EQ(actual.tier_fraction->size(), tiers.size());
  for (double value : *actual.tier_fraction) {
    check(value);
  }
  EXPECT_EQ(actual.eval, 0);
  EXPECT_EQ(actual.eval_jobs, 0);
  EXPECT_FALSE(actual.ratio_to_opt);
  if (actual.transitions) {
    std::size_t pairs = 0;
    for (const auto& from : tiers) {
      for (const auto& to : tiers) {
        if (from == to) {
          continue;
        }
        std::int64_t count = 0;
        ASSERT_TRUE(input >> count);
        if (count) {
          ++pairs;
          EXPECT_EQ(actual.transitions->at(std::format("{}->{}", from, to)), count);
        }
      }
    }
    EXPECT_EQ(actual.transitions->size(), pairs);
  }
  char separator = 0;
  ASSERT_TRUE(input >> separator);
  EXPECT_EQ(separator, ';');
}

void compare_window(std::istream& input, const AlphaWindowTable& table,
                    const std::vector<std::size_t>& indices, const WindowMetrics& exact) {
  auto metrics = table.evaluate_window(indices);
  EXPECT_FALSE(metrics.transitions);
  check_metrics(input, metrics, table.tiers);
  EXPECT_NEAR(metrics.total, exact.total, 1e-9 * exact.total);
  EXPECT_NEAR(metrics.move, exact.move, 1e-9);
  EXPECT_NEAR(metrics.storage, exact.storage, 1e-9 * exact.storage);
  EXPECT_NEAR(metrics.access, exact.access, 1e-9 * exact.access);
  EXPECT_EQ(metrics.cold_access_ratio, exact.cold_access_ratio);
  EXPECT_EQ(metrics.mean_latency_ms, exact.mean_latency_ms);
  EXPECT_EQ(metrics.tier_fraction, exact.tier_fraction);
}

void check_datasets(std::istream& exact, std::istream& table, int datasets, bool explicit_end) {
  auto model = load_cost_model(TIERING_ALGO_FIXTURE_DIR "/fast_cost.json");
  ASSERT_TRUE(model);
  for (int i = 0; i < datasets; ++i) {
    SCOPED_TRACE(i);
    std::size_t n = 0, initial = 0;
    ASSERT_TRUE(exact >> n >> initial);
    std::vector<std::string> tiers = {"T0", "T1", "T2", "T3"};
    tiers.resize(n);
    double alpha = read_hex(exact);
    std::int64_t minimum = 0;
    Windows windows{0, 0, 8, 15};
    ASSERT_TRUE(exact >> minimum >> windows.train_start);
    Dataset data;
    data.objects.resize(10);
    for (auto& obj : data.objects) {
      ASSERT_TRUE(exact >> obj.size >> obj.create_day);
      obj.end_day = windows.end;
      if (explicit_end) {
        ASSERT_TRUE(exact >> obj.end_day);
      }
      for (auto day = obj.create_day; day < obj.end_day; ++day) {
        std::uint32_t count = 0;
        ASSERT_TRUE(exact >> count);
        if (count) {
          obj.accesses.push_back({day, count});
        }
      }
    }
    const std::vector<double> grid{.05, alpha, 1., 2., 5.};
    auto tables =
        build_alpha_tables(data, *model, tiers, initial, alpha, grid, minimum, windows, 100000);
    ASSERT_TRUE(tables);
    std::int64_t train_pairs = 0, test_pairs = 0;
    ASSERT_TRUE(table >> train_pairs >> test_pairs);
    EXPECT_EQ(tables->train.n_pairs, train_pairs);
    EXPECT_EQ(tables->test.n_pairs, test_pairs);
    for (std::size_t start = 0; start < 3; ++start) {
      std::vector<double> theta;
      std::vector<std::size_t> indices;
      for (auto j = n - 1; j > 0; --j) {
        indices.push_back(start + j - 1);
        theta.push_back(grid[indices.back()]);
      }
      auto result = evaluate(data, *model, tiers, initial, alpha, theta, minimum, windows);
      ASSERT_TRUE(result);
      auto oracle = [&](std::int64_t first, std::int64_t end) {
        return simulate_window_oracle(data, *model, tiers, static_cast<int>(initial), alpha, theta,
                                      minimum, first, end);
      };
      auto train = oracle(windows.train_start, windows.split);
      auto test = oracle(windows.split, windows.end);
      auto full = oracle(windows.train_start, windows.end);
      ASSERT_TRUE(train);
      ASSERT_TRUE(test);
      ASSERT_TRUE(full);
      EXPECT_EQ(result->train, *train);
      EXPECT_EQ(result->test, *test);
      EXPECT_NEAR(result->train.total + result->test.total, full->total, 1e-9);
      ASSERT_TRUE(result->train.transitions);
      ASSERT_TRUE(result->test.transitions);
      check_metrics(exact, result->train, tiers);
      check_metrics(exact, result->test, tiers);
      compare_window(table, tables->train, indices, *train);
      compare_window(table, tables->test, indices, *test);
    }
  }
}

// Go PCG(1234,5678). Each block has ten sparse objects and three overlapping
// runs of descending thresholds. The first object reaches alpha on its first day.
TEST(Fast, MatchesGoWindowMetrics) {
  std::ifstream exact(TIERING_ALGO_FIXTURE_DIR "/fast_exact.txt");
  std::ifstream table(TIERING_ALGO_FIXTURE_DIR "/fast_table.txt");
  check_datasets(exact, table, 210, false);
  EXPECT_TRUE((table >> std::ws).eof());
  EXPECT_TRUE((exact >> std::ws).eof());
}

// Go PCG(156,903). Each object includes its exclusive end day. Exact and table
// metrics alternate in the same file, with pair counts before the first candidate.
TEST(Fast, MatchesGoAcrossObjectLifetimesAndSilentWindows) {
  std::ifstream edges(TIERING_ALGO_FIXTURE_DIR "/fast_edges.txt");
  check_datasets(edges, edges, 60, true);
  EXPECT_TRUE((edges >> std::ws).eof());
}

TEST(Fast, ChargesInitialTierUntilFirstDecision) {
  auto model = load_cost_model(TIERING_ALGO_FIXTURE_DIR "/fast_cost.json");
  ASSERT_TRUE(model);
  Dataset data;
  data.objects.push_back({"obj", 0, "", 0, 3, 10, {{0, 2}, {1, 1}}});
  const std::vector<std::string> tiers{"T0", "T1"};
  const std::vector<double> theta{1};
  auto result = evaluate(data, *model, tiers, 1, .5, theta, 10, {0, 0, 1, 3});
  ASSERT_TRUE(result);
  EXPECT_EQ(result->train.cold_access_ratio.at(0), 1);
  const std::map<std::string, std::int64_t> moves{{"T1->T0", 1}};
  EXPECT_EQ(result->test.transitions, moves);
  EXPECT_EQ(result->test.cold_access_ratio.at(0), 0);
  EXPECT_EQ(result->test.tier_fraction, std::vector<double>({1, 0}));
  auto invalid = evaluate(data, *model, tiers, 1, 1, theta, 10, {0, 0, 1, 3});
  ASSERT_FALSE(invalid);
  EXPECT_TRUE(invalid.error().message.starts_with("evaluate ewma obj obj day 0:"));
}

}  // namespace
}  // namespace tiering::algo::fast
