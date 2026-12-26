// SPDX-License-Identifier: LGPL-2.1-or-later
#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <utility>

#include "fullsim_test_helpers.h"
#include "tiering/algo/aggregate.h"
#include "tiering/algo/cost.h"
#include "tiering/algo/fullsim.h"
#include "tiering/policy.h"

namespace tiering::algo {
namespace {

using fullsim_test::load_aws_cost;
using fullsim_test::make_base_policy;

TEST(FullSim, PreprocessExcludesOutOfWindowWithoutReservingAndPreservesOrder) {
  Dataset excluded;
  excluded.config = DatasetConfig{.start_day = 2, .n_days = 3};
  Object excl_obj;
  excl_obj.id = "excl";
  excl_obj.index = 0;
  excl_obj.create_day = 0;
  excl_obj.end_day = 10;
  excl_obj.size = 1024;
  for (int i = 0; i < 50; ++i) {
    excl_obj.accesses.push_back(DayCount{.day = 1, .count = 1});
    excl_obj.accesses.push_back(DayCount{.day = 5, .count = 1});
  }
  excluded.objects.push_back(std::move(excl_obj));

  const auto pre_excl = preprocess(excluded);
  ASSERT_TRUE(pre_excl.has_value()) << pre_excl.error().message;
  EXPECT_EQ(pre_excl->size(), 0u);
  EXPECT_EQ(pre_excl->capacity(), 0u);

  Dataset ordered;
  ordered.config = DatasetConfig{.start_day = 0, .n_days = 4};
  ordered.objects.push_back(Object{
      .id = "a",
      .index = 0,
      .label_class = {},
      .create_day = 0,
      .end_day = 4,
      .size = 1024,
      .accesses = {DayCount{.day = 2, .count = 10}, DayCount{.day = 2, .count = 20}},
  });
  ordered.objects.push_back(Object{
      .id = "b",
      .index = 1,
      .label_class = {},
      .create_day = 0,
      .end_day = 4,
      .size = 1024,
      .accesses = {DayCount{.day = 2, .count = 30}},
  });

  const auto pre_ord = preprocess(ordered);
  ASSERT_TRUE(pre_ord.has_value()) << pre_ord.error().message;
  const auto day2 = pre_ord->accesses_on(2);
  ASSERT_EQ(day2.size(), 3u);
  EXPECT_EQ(day2[0].obj_idx, 0);
  EXPECT_EQ(day2[0].count, 10u);
  EXPECT_EQ(day2[1].obj_idx, 0);
  EXPECT_EQ(day2[1].count, 20u);
  EXPECT_EQ(day2[2].obj_idx, 1);
  EXPECT_EQ(day2[2].count, 30u);
  EXPECT_TRUE(pre_ord->accesses_on(-1).empty());
  EXPECT_TRUE(pre_ord->accesses_on(4).empty());
}

TEST(FullSim, RejectsInvalidDatasetAndMismatchedPreprocessedData) {
  const CostModel cm = load_aws_cost();
  const Policy base_pol = make_base_policy();
  const Candidate cand{
      .id = {},
      .alpha = 0.5,
      .theta = {1.0, 0.25, 0.0},
      .min_object_size_bytes = 0,
      .defer_days = 1,
      .max_eval_horizon_days = 10,
      .is_baseline = false,
  };
  const SimulationConfig cfg{
      .cost_model = &cm,
      .base_policy = base_pol,
      .warmup_days = 0,
      .split_day = 2,
      .initial_tier = 0,
      .initial_storage_class = "STANDARD",
      .labels = {},
      .record_details = false,
  };

  Dataset neg_start;
  neg_start.config = DatasetConfig{.start_day = -1, .n_days = 4};
  EXPECT_FALSE(preprocess(neg_start).has_value());
  EXPECT_FALSE(run_candidate(neg_start, nullptr, cfg, cand).has_value());

  Dataset neg_days;
  neg_days.config = DatasetConfig{.start_day = 0, .n_days = -1};
  EXPECT_FALSE(preprocess(neg_days).has_value());
  EXPECT_FALSE(run_candidate(neg_days, nullptr, cfg, cand).has_value());

  Dataset ovf;
  ovf.config = DatasetConfig{.start_day = std::numeric_limits<std::int64_t>::max(), .n_days = 1};
  EXPECT_FALSE(preprocess(ovf).has_value());
  EXPECT_FALSE(run_candidate(ovf, nullptr, cfg, cand).has_value());

  Dataset bad_idx;
  bad_idx.config = DatasetConfig{.start_day = 0, .n_days = 4};
  bad_idx.objects.push_back(Object{.id = "a",
                                   .index = 1,
                                   .label_class = {},
                                   .create_day = 0,
                                   .end_day = 4,
                                   .size = 1024,
                                   .accesses = {}});
  EXPECT_FALSE(preprocess(bad_idx).has_value());
  EXPECT_FALSE(run_candidate(bad_idx, nullptr, cfg, cand).has_value());

  Dataset valid;
  valid.config = DatasetConfig{.start_day = 0, .n_days = 4};
  valid.objects.push_back(Object{.id = "a",
                                 .index = 0,
                                 .label_class = {},
                                 .create_day = 0,
                                 .end_day = 4,
                                 .size = 1024,
                                 .accesses = {DayCount{.day = 0, .count = 1}}});
  valid.objects.push_back(Object{.id = "b",
                                 .index = 1,
                                 .label_class = {},
                                 .create_day = 0,
                                 .end_day = 4,
                                 .size = 1024,
                                 .accesses = {DayCount{.day = 0, .count = 1}}});
  const auto pre_two = preprocess(valid);
  ASSERT_TRUE(pre_two.has_value()) << pre_two.error().message;

  Dataset one_obj = valid;
  one_obj.objects.pop_back();
  EXPECT_FALSE(run_candidate(one_obj, &*pre_two, cfg, cand).has_value());

  Dataset diff_days = valid;
  diff_days.config.n_days = 5;
  EXPECT_FALSE(run_candidate(diff_days, &*pre_two, cfg, cand).has_value());

  Dataset diff_start = valid;
  diff_start.config.start_day = 1;
  EXPECT_FALSE(run_candidate(diff_start, &*pre_two, cfg, cand).has_value());

  SimulationConfig neg_warmup = cfg;
  neg_warmup.warmup_days = -1;
  EXPECT_FALSE(run_candidate(valid, &*pre_two, neg_warmup, cand).has_value());
}
}  // namespace
}  // namespace tiering::algo
