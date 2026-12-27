// SPDX-License-Identifier: LGPL-2.1-or-later
#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>

#include "tiering/algo/aggregate.h"
#include "tiering/algo/artifact.h"
#include "tiering/algo/config.h"
#include "tiering/algo/fast.h"
#include "tiering/policy.h"

namespace tiering::algo::fast {
TEST(FastGrid, ChecksPointBudgetClearlyInsideAndOutside) {
  Policy policy;
  policy.tiers = {{"T0", {}, 1}, {"T1", {}, 0}};
  auto inside = build_theta_grid({1, 600000000.0, .5, 51, {}}, policy);
  ASSERT_TRUE(inside);
  EXPECT_EQ(inside->size(), 51U);
  EXPECT_FALSE(build_theta_grid({1, 600000000.0, .5, 50, {}}, policy));
}

TEST(FastGrid, ChecksThreeTierBudgetBeforeGeneratingPoints) {
  Policy policy;
  policy.tiers.resize(3);
  auto boundary = build_theta_grid({1, std::pow(1.001, 2048), .001, 3000, {}}, policy);
  ASSERT_FALSE(boundary);
  EXPECT_EQ(boundary.error().message, "theta grid size squared 4198401 exceeds 4,194,304 for T=3");
  // Generating these powers first would overflow and fail the monotonicity check.
  auto over = build_theta_grid({1e-300, 1e300, .7, 3000, {}}, policy);
  ASSERT_FALSE(over);
  EXPECT_TRUE(over.error().message.starts_with("theta grid size squared"));
}

TEST(FastGrid, MergesGeometricStepsEndpointsAndPolicyExactly) {
  Policy policy;
  policy.tiers = {{"STANDARD", {}, 2}, {"COLD", {}, 0}};
  ThetaGridConfig cfg{.001,
                      1,
                      .5,
                      100,
                      {.7, .7, 1, 0, -1, std::numeric_limits<double>::infinity(),
                       std::numeric_limits<double>::quiet_NaN()}};
  std::vector<double> expected{1, .7, 2};
  for (int k = 0; k <= 17; ++k) {
    expected.push_back(.001 * std::pow(1.5, k));
  }
  std::sort(expected.begin(), expected.end());
  auto grid = build_theta_grid(cfg, policy);
  ASSERT_TRUE(grid);
  EXPECT_EQ(*grid, expected);
  cfg.max_points = 5;
  EXPECT_FALSE(build_theta_grid(cfg, policy));
}

TEST(FastGrid, CountsPreviousScoresOnlyForEligibleTrainingDays) {
  Dataset data;
  data.objects.push_back({"obj", 0, {}, 0, 180, 4096, {{0, 10}}});
  Windows windows{0, 0, 180, 180};
  auto stats = count_out_of_range(data, .99, 1e-4, 1, 0, windows);
  ASSERT_TRUE(stats);
  EXPECT_EQ(*stats, (OutOfRangeStats{179, 16, 160, 1}));
  EXPECT_EQ(count_out_of_range(data, .99, 1e-4, 1, 4097, windows).value(), OutOfRangeStats{});
  EXPECT_EQ(count_out_of_range(data, .5, 2.5, 5, 4096, {0, 1, 3, 180}).value(),
            (OutOfRangeStats{2, 0, 0, 0}));
  EXPECT_FALSE(count_out_of_range(data, -1, 1, 2, 0, windows));
}

TEST(FastGrid, RejectsExcessStepsBeforeAllocationAndChecksMergedSize) {
  Policy policy;
  policy.tiers = {{"STANDARD", {}, 1}, {"COLD", {}, .25}, {"GLACIER", {}, 0}};
  for (const auto& cfg : std::vector<ThetaGridConfig>{{.01, 10, 1e-20, 100, {}},
                                                      {.01, 10, 1e-10, 1024, {}},
                                                      {1e-300, 1e300, .05, 1024, {}},
                                                      {.5, 1, 1, 2, {}},
                                                      {0, 1, 1, 2, {}},
                                                      {1, 1, 1, 2, {}},
                                                      {1, 2, 0, 2, {}},
                                                      {1, 2, 1, 1, {}}}) {
    EXPECT_FALSE(build_theta_grid(cfg, policy));
  }
  ThetaGridConfig cfg{.5, 1, 1, 3000, {}};
  for (int i = 2; i <= 2046; ++i) {
    cfg.extra.push_back(i);
  }
  ASSERT_EQ(build_theta_grid(cfg, policy).value().size(), 2048U);
  cfg.extra.push_back(2047);
  EXPECT_FALSE(build_theta_grid(cfg, policy));
}
}  // namespace tiering::algo::fast
