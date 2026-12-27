// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/policy.h"

#include <gtest/gtest.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "test_helpers.h"
#include "tiering/go_math.h"
#include "tiering/transition.h"

namespace tiering {
namespace {

Policy default_test_policy() {
  return Policy{
      .ewma_alpha = 0.5,
      .tiers =
          {
              Tier{.storage_class = "STANDARD", .also_matches = {"HOT"}, .min_score = 1.0},
              Tier{.storage_class = "COLD", .also_matches = {"WARM"}, .min_score = 0.25},
              Tier{.storage_class = "GLACIER", .also_matches = {}, .min_score = 0.0},
          },
      .min_object_size_bytes = 1024,
      .defer_days = 1,
      .max_eval_horizon_days = 3650,
  };
}

TEST(Policy, ComputesGoldenNextEvalDays) {
  const Policy policy{
      .ewma_alpha = 0.5,
      .tiers =
          {
              Tier{.storage_class = "T1", .also_matches = {}, .min_score = 1.0},
              Tier{.storage_class = "T2", .also_matches = {}, .min_score = 0.25},
              Tier{.storage_class = "T3", .also_matches = {}, .min_score = 0.1},
              Tier{.storage_class = "T4", .also_matches = {}, .min_score = 0.0},
          },
      .min_object_size_bytes = 0,
      .defer_days = 1,
      .max_eval_horizon_days = 3650,
  };
  constexpr std::int64_t kToday = 100;

  struct Case {
    double score;
    int tier_idx;
    std::optional<std::int64_t> want;
    const char* desc;
  };

  const std::vector<Case> cases = {
      {.score = 2.75, .tier_idx = 0, .want = 102, .desc = "S=2.75, theta=1.0"},
      {.score = 2.75, .tier_idx = 2, .want = 105, .desc = "S=2.75, theta=0.1"},
      {.score = 1.0, .tier_idx = 1, .want = 103, .desc = "S=1.0, theta=0.25 boundary"},
      {.score = 2.0, .tier_idx = 0, .want = 102, .desc = "S=2.0, theta=1.0 boundary"},
      {.score = 0.5, .tier_idx = 1, .want = 102, .desc = "S=0.5, theta=0.25"},
      {.score = 5.0, .tier_idx = 3, .want = std::nullopt, .desc = "S=5.0, theta=0 last tier"},
      {.score = 0.1, .tier_idx = 1, .want = 101, .desc = "S=0.1, theta=0.25 (S < theta)"},
  };

  for (const auto& tc : cases) {
    const auto got = next_eval_day(policy, tc.score, tc.tier_idx, kToday);
    ASSERT_TRUE(got.has_value()) << tc.desc;
    EXPECT_EQ(*got, tc.want) << tc.desc;
  }
}

TEST(Policy, ValidatesConstraints) {
  const Policy valid = default_test_policy();
  EXPECT_TRUE(validate_policy(valid).has_value());

  Policy p = valid;
  p.ewma_alpha = 0.0;
  expect_invalid_code(validate_policy(p), EINVAL, "alpha = 0");

  p = valid;
  p.ewma_alpha = 1.0;
  expect_invalid_code(validate_policy(p), EINVAL, "alpha = 1");

  p = valid;
  p.ewma_alpha = std::numeric_limits<double>::quiet_NaN();
  expect_invalid_code(validate_policy(p), EINVAL, "alpha = NaN");

  p = valid;
  p.tiers = {
      Tier{.storage_class = "STANDARD", .also_matches = {}, .min_score = 1.0},
      Tier{.storage_class = "COLD", .also_matches = {}, .min_score = 1.5},
      Tier{.storage_class = "GLACIER", .also_matches = {}, .min_score = 0.0},
  };
  expect_invalid_code(validate_policy(p), EINVAL, "non-decreasing min_score");

  p = valid;
  p.tiers = {
      Tier{.storage_class = "STANDARD", .also_matches = {}, .min_score = 1.0},
      Tier{.storage_class = "COLD", .also_matches = {}, .min_score = 0.5},
  };
  expect_invalid_code(validate_policy(p), EINVAL, "last tier min_score != 0");

  p = valid;
  p.tiers = {
      Tier{.storage_class = "STANDARD", .also_matches = {"COLD"}, .min_score = 1.0},
      Tier{.storage_class = "COLD", .also_matches = {}, .min_score = 0.0},
  };
  expect_invalid_code(validate_policy(p), EINVAL, "duplicate class across also_matches");

  p = valid;
  p.tiers.clear();
  for (int i = 0; i < 8; ++i) {
    p.tiers.push_back(Tier{
        .storage_class = std::string(1, static_cast<char>('A' + i)),
        .also_matches = {},
        .min_score = static_cast<double>(10 - i),
    });
  }
  p.tiers.push_back(Tier{.storage_class = "Z", .also_matches = {}, .min_score = 0.0});
  expect_invalid_code(validate_policy(p), EINVAL, "9 tiers exceeds max 8");

  p = valid;
  p.defer_days = 0;
  expect_invalid_code(validate_policy(p), EINVAL, "defer_days = 0");
}

TEST(Policy, MapsStorageClassesToTiers) {
  const Policy policy = default_test_policy();
  EXPECT_EQ(tier_of(policy, "STANDARD"), 0);
  EXPECT_EQ(tier_of(policy, "HOT"), 0);
  EXPECT_EQ(tier_of(policy, "COLD"), 1);
  EXPECT_EQ(tier_of(policy, "WARM"), 1);
  EXPECT_EQ(tier_of(policy, "GLACIER"), 2);
  EXPECT_EQ(tier_of(policy, "UNKNOWN_CLASS"), -1);
  EXPECT_EQ(tier_of(policy, ""), 0);
}

TEST(Policy, EvaluatesDecisionMatrixAndBlockPrecedence) {
  const Policy policy = default_test_policy();
  constexpr std::int64_t kToday = 100;

  // Unknown storage class.
  const ObjectSnapshot snap_unknown{
      .mtime_ns = 0,
      .olh_epoch = 0,
      .size = 5000,
      .storage_class = "WEIRD",
      .has_id_tag = true,
      .is_current = true,
  };
  auto d = decide(policy, 0.1, snap_unknown, "my-key", kToday);
  ASSERT_TRUE(d.has_value());
  EXPECT_EQ(d->action, ActionType::kRecalc);
  EXPECT_EQ(d->blocked_reason, "unknown_storage_class");
  EXPECT_EQ(d->next_eval_day, kToday + policy.defer_days);
  EXPECT_EQ(d->cur_tier, -1);
  EXPECT_EQ(d->want_tier, 2);

  // Already in desired tier.
  const ObjectSnapshot snap_std{
      .mtime_ns = 0,
      .olh_epoch = 0,
      .size = 5000,
      .storage_class = "STANDARD",
      .has_id_tag = true,
      .is_current = true,
  };
  d = decide(policy, 1.5, snap_std, "my-key", kToday);
  ASSERT_TRUE(d.has_value());
  EXPECT_EQ(d->action, ActionType::kRecalc);
  EXPECT_TRUE(d->blocked_reason.empty());
  EXPECT_EQ(d->next_eval_day, 101);

  // Too small (also verify precedence over no_id_tag and null_noncurrent).
  const ObjectSnapshot snap_small{
      .mtime_ns = 0,
      .olh_epoch = 0,
      .size = 500,
      .storage_class = "STANDARD",
      .has_id_tag = false,
      .is_current = false,
  };
  d = decide(policy, 0.5, snap_small, "my-key", kToday);
  ASSERT_TRUE(d.has_value());
  EXPECT_EQ(d->action, ActionType::kRecalc);
  EXPECT_EQ(d->blocked_reason, "too_small");
  EXPECT_EQ(d->next_eval_day, kToday + policy.defer_days);

  // Missing real ID tag (also verify precedence over null_noncurrent).
  const ObjectSnapshot snap_no_tag{
      .mtime_ns = 0,
      .olh_epoch = 0,
      .size = 5000,
      .storage_class = "STANDARD",
      .has_id_tag = false,
      .is_current = false,
  };
  d = decide(policy, 0.5, snap_no_tag, "my-key", kToday);
  ASSERT_TRUE(d.has_value());
  EXPECT_EQ(d->action, ActionType::kRecalc);
  EXPECT_EQ(d->blocked_reason, "no_id_tag");
  EXPECT_EQ(d->next_eval_day, kToday + policy.defer_days);

  // Null noncurrent object (unversioned key without 0xFF).
  const ObjectSnapshot snap_null_noncurrent{
      .mtime_ns = 0,
      .olh_epoch = 0,
      .size = 5000,
      .storage_class = "STANDARD",
      .has_id_tag = true,
      .is_current = false,
  };
  d = decide(policy, 0.5, snap_null_noncurrent, "unversioned-key", kToday);
  ASSERT_TRUE(d.has_value());
  EXPECT_EQ(d->action, ActionType::kRecalc);
  EXPECT_EQ(d->blocked_reason, "null_noncurrent");
  EXPECT_EQ(d->next_eval_day, kToday + policy.defer_days);

  // Versioned noncurrent object (key contains 0xFF) is allowed to transition.
  const std::string versioned_key("versioned\xffv123", 14);
  d = decide(policy, 0.5, snap_null_noncurrent, versioned_key, kToday);
  ASSERT_TRUE(d.has_value());
  EXPECT_EQ(d->action, ActionType::kTransition);
  EXPECT_EQ(d->target, "COLD");
  EXPECT_FALSE(d->next_eval_day.has_value());

  // Eligible current object transitions to desired tier.
  d = decide(policy, 0.5, snap_std, "my-key", kToday);
  ASSERT_TRUE(d.has_value());
  EXPECT_EQ(d->action, ActionType::kTransition);
  EXPECT_EQ(d->target, "COLD");
  EXPECT_FALSE(d->next_eval_day.has_value());
}

TEST(Policy, TreatsSizesAboveInt64MaxAsTooSmallLikeGo) {
  const Policy policy = default_test_policy();
  constexpr std::int64_t kToday = 100;

  for (const std::uint64_t huge_size :
       {std::uint64_t{1} << 63, std::numeric_limits<std::uint64_t>::max()}) {
    const ObjectSnapshot snap{
        .mtime_ns = 0,
        .olh_epoch = 0,
        .size = huge_size,
        .storage_class = "STANDARD",
        .has_id_tag = true,
        .is_current = true,
    };
    const auto d = decide(policy, 0.5, snap, "my-key", kToday);
    ASSERT_TRUE(d.has_value());
    EXPECT_EQ(d->action, ActionType::kRecalc);
    EXPECT_EQ(d->blocked_reason, "too_small");
    EXPECT_EQ(d->next_eval_day, kToday + policy.defer_days);
  }
}

TEST(Policy, SatisfiesBinarySearchInvariantOnNextEvalDayEdgeCases) {
  constexpr std::int64_t kToday = 100;

  struct Case {
    Policy policy;
    double score;
    int tier_idx;
    const char* desc;
  };

  const std::vector<Case> cases = {
      {.policy = {.ewma_alpha = 1e-20,
                  .tiers = {{.storage_class = "T1", .also_matches = {}, .min_score = 1.0},
                            {.storage_class = "T2", .also_matches = {}, .min_score = 0.0}},
                  .min_object_size_bytes = 0,
                  .defer_days = 0,
                  .max_eval_horizon_days = 3650},
       .score = 2.0,
       .tier_idx = 0,
       .desc = "alpha=1e-20"},
      {.policy = {.ewma_alpha = 0.999999,
                  .tiers = {{.storage_class = "T1", .also_matches = {}, .min_score = 1.0},
                            {.storage_class = "T2", .also_matches = {}, .min_score = 0.0}},
                  .min_object_size_bytes = 0,
                  .defer_days = 0,
                  .max_eval_horizon_days = 3650},
       .score = 2.0,
       .tier_idx = 0,
       .desc = "alpha=0.999999"},
      {.policy = {.ewma_alpha = 0.5,
                  .tiers = {{.storage_class = "T1", .also_matches = {}, .min_score = 1e-300},
                            {.storage_class = "T2", .also_matches = {}, .min_score = 0.0}},
                  .min_object_size_bytes = 0,
                  .defer_days = 0,
                  .max_eval_horizon_days = 3650},
       .score = 1e18,
       .tier_idx = 0,
       .desc = "S=1e18, theta=1e-300"},
      {.policy = {.ewma_alpha = 0.5,
                  .tiers = {{.storage_class = "T1", .also_matches = {}, .min_score = 0.25},
                            {.storage_class = "T2", .also_matches = {}, .min_score = 0.0}},
                  .min_object_size_bytes = 0,
                  .defer_days = 0,
                  .max_eval_horizon_days = 2},
       .score = 1.0,
       .tier_idx = 0,
       .desc = "S=1, theta=0.25, H=2 boundary"},
      {.policy = {.ewma_alpha = 0.5,
                  .tiers = {{.storage_class = "T1", .also_matches = {}, .min_score = 0.25},
                            {.storage_class = "T2", .also_matches = {}, .min_score = 0.0}},
                  .min_object_size_bytes = 0,
                  .defer_days = 0,
                  .max_eval_horizon_days = 1},
       .score = 1.0,
       .tier_idx = 0,
       .desc = "H=1"},
  };

  for (const auto& tc : cases) {
    const auto res = next_eval_day(tc.policy, tc.score, tc.tier_idx, kToday);
    ASSERT_TRUE(res.has_value()) << tc.desc;
    const std::optional<std::int64_t> maybe_day = *res;
    if (!maybe_day.has_value()) {
      ADD_FAILURE() << tc.desc << ": expected a scheduled day";
      continue;
    }

    const std::int64_t horizon = tc.policy.max_eval_horizon_days;
    const double theta = tc.policy.tiers[static_cast<std::size_t>(tc.tier_idx)].min_score;
    const double q = 1.0 - tc.policy.ewma_alpha;
    const auto pred = [&](std::int64_t k) {
      return tc.score * go_pow(q, static_cast<double>(k)) < theta;
    };

    const std::int64_t next_day = *maybe_day;
    const std::int64_t k = next_day - kToday;
    if (!pred(horizon)) {
      EXPECT_EQ(next_day, kToday + horizon) << tc.desc;
    } else {
      EXPECT_TRUE(pred(k)) << tc.desc << " k=" << k;
      if (k > 1) {
        EXPECT_FALSE(pred(k - 1)) << tc.desc << " k=" << k;
      }
    }
  }
}

TEST(Policy, HandlesDayOverflowAndInvalidScores) {
  const std::int64_t today = std::numeric_limits<std::int64_t>::max() - 1;
  EXPECT_TRUE(add_days(today, 1).has_value());
  expect_invalid_code(add_days(today, 2), EOVERFLOW, "today + 2 overflow");
  expect_invalid_code(add_days(100, -1), EOVERFLOW, "negative days");

  const Policy policy = default_test_policy();
  expect_invalid_code(next_eval_day(policy, 2.0, 0, today), EOVERFLOW, "next_eval_day overflow");
  expect_invalid_code(next_eval_day(policy, 2.0, -1, 100), EINVAL, "tier_idx < 0");
  expect_invalid_code(next_eval_day(policy, 2.0, 3, 100), EINVAL, "tier_idx >= size");

  Policy overflow_policy = policy;
  overflow_policy.defer_days = 2;
  const ObjectSnapshot unknown{
      .mtime_ns = 0,
      .olh_epoch = 0,
      .size = 0,
      .storage_class = "UNKNOWN",
      .has_id_tag = false,
      .is_current = false,
  };
  expect_invalid_code(decide(overflow_policy, 0.5, unknown, "key", today), EOVERFLOW,
                      "decide unknown_storage_class overflow");

  for (const double bad_score :
       {std::numeric_limits<double>::quiet_NaN(), -1.0, std::numeric_limits<double>::infinity(),
        -std::numeric_limits<double>::infinity()}) {
    expect_invalid_code(next_eval_day(policy, bad_score, 0, 100), EDOM, "invalid score");
  }
}

}  // namespace
}  // namespace tiering
