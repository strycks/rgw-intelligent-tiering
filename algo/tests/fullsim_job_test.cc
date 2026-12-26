// SPDX-License-Identifier: LGPL-2.1-or-later
#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <vector>

#include "fullsim_test_helpers.h"
#include "tiering/algo/artifact.h"
#include "tiering/algo/cost.h"
#include "tiering/algo/fullsim.h"
#include "tiering/ewma.h"
#include "tiering/policy.h"

namespace tiering::algo {
namespace {

using fullsim_test::load_aws_cost;
using fullsim_test::make_base_policy;
using fullsim_test::require_opt;

TEST(FullSim, NextEvalDayClampsToMaxHorizon) {
  Policy pol = make_base_policy();
  pol.max_eval_horizon_days = 5;

  const auto next = next_eval_day(pol, 1000000.0, 0, 10);
  ASSERT_TRUE(next.has_value()) << next.error().message;
  ASSERT_TRUE(next->has_value());
  EXPECT_EQ(require_opt(*next, "next_eval_day"), 15);
}

TEST(FullSim, EvaluateJobK0LeavesStateAndRehintsOnNewEvents) {
  const CostModel cm = load_aws_cost();
  const Policy pol = make_base_policy();

  SimState st{.last_eval_day = 5, .last_cnt = 2, .score = 0.75};
  SimSchedule schedule;

  const auto res = evaluate_job(5, "obj-sim-11", &st, "COLD", 1024, 4, pol, cm, schedule, 0);
  ASSERT_TRUE(res.has_value()) << res.error().message;

  EXPECT_EQ(res->outcome, JobOutcome::kK0);
  EXPECT_EQ(res->new_tier, "COLD");
  EXPECT_EQ(res->new_tier_idx, 1);
  EXPECT_EQ(res->next_eval_day, -1);
  EXPECT_EQ(res->score, 0.75);
  EXPECT_EQ(st.score, 0.75);
  EXPECT_EQ(st.last_cnt, 2);
  EXPECT_EQ(st.last_eval_day, 5);
  EXPECT_TRUE(schedule.contains(5, 0));

  SimSchedule schedule_no_hint;
  const auto res_same =
      evaluate_job(5, "obj-sim-11", &st, "COLD", 1024, 2, pol, cm, schedule_no_hint, 0);
  ASSERT_TRUE(res_same.has_value()) << res_same.error().message;
  EXPECT_EQ(res_same->outcome, JobOutcome::kK0);
  EXPECT_TRUE(schedule_no_hint.empty());
}

TEST(FullSim, EvaluateJobMissingStateWithNoEventsReturnsNoData) {
  const CostModel cm = load_aws_cost();
  const Policy pol = make_base_policy();
  SimSchedule schedule;

  const auto res = evaluate_job(3, "obj-empty", nullptr, "STANDARD", 1024, 0, pol, cm, schedule, 7);
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->outcome, JobOutcome::kNoData);
  EXPECT_EQ(res->next_eval_day, -1);
  EXPECT_EQ(res->new_tier, "STANDARD");
  EXPECT_EQ(res->new_tier_idx, 0);
  EXPECT_TRUE(schedule.empty());
}

TEST(FullSim, EvaluateJobMissingStateUsesK1AndZeroBase) {
  const CostModel cm = load_aws_cost();
  const Policy pol = make_base_policy();
  SimSchedule schedule;

  const std::int64_t size = std::int64_t{1024} * 1024 * 1024;
  const auto res = evaluate_job(4, "obj-new", nullptr, "STANDARD", size, 1, pol, cm, schedule, 2);
  ASSERT_TRUE(res.has_value()) << res.error().message;

  const auto expected_score = ewma_update(0.0, 1, 1, 0.5);
  ASSERT_TRUE(expected_score.has_value());
  EXPECT_EQ(res->outcome, JobOutcome::kTransition);
  EXPECT_EQ(res->k, 1);
  EXPECT_EQ(res->score, *expected_score);
  EXPECT_EQ(res->new_tier, "COLD");
  EXPECT_EQ(res->new_tier_idx, 1);
  EXPECT_EQ(res->move_pair, "STANDARD->COLD");
  EXPECT_EQ(res->move_cost, cm.move_cost(size, "STANDARD", "COLD"));
  EXPECT_EQ(res->next_eval_day, 6);
  EXPECT_TRUE(schedule.contains(6, 2));
}

TEST(FullSim, EvaluateJobUpdatesStateOnTransitionAndRecalcAndTooSmall) {
  const CostModel cm = load_aws_cost();
  Policy pol = make_base_policy();
  pol.min_object_size_bytes = 4096;
  pol.defer_days = 3;

  SimState st{.last_eval_day = 1, .last_cnt = 1, .score = 0.5};
  SimSchedule schedule;

  const auto small = evaluate_job(4, "obj-small", &st, "STANDARD", 1024, 1, pol, cm, schedule, 0);
  ASSERT_TRUE(small.has_value()) << small.error().message;
  EXPECT_EQ(small->outcome, JobOutcome::kTooSmall);
  EXPECT_EQ(small->k, 3);
  EXPECT_EQ(small->next_eval_day, 7);
  EXPECT_EQ(st.last_eval_day, 4);
  EXPECT_EQ(st.last_cnt, 1);
  EXPECT_EQ(st.score, small->score);
  EXPECT_TRUE(schedule.contains(7, 0));

  SimState st_last{.last_eval_day = 4, .last_cnt = 1, .score = 0.0625};
  SimSchedule schedule_last;
  const auto last = evaluate_job(5, "obj-last", &st_last, "GLACIER", std::int64_t{1024} * 1024, 1,
                                 pol, cm, schedule_last, 1);
  ASSERT_TRUE(last.has_value()) << last.error().message;
  EXPECT_EQ(last->outcome, JobOutcome::kRecalc);
  EXPECT_EQ(last->next_eval_day, -1);
  EXPECT_TRUE(schedule_last.empty());
  EXPECT_EQ(st_last.last_eval_day, 5);
  EXPECT_EQ(st_last.score, last->score);
}

TEST(FullSim, EvaluateJobClampsCounterDecreaseAndRejectsOverflow) {
  const CostModel cm = load_aws_cost();
  const Policy pol = make_base_policy();

  SimState st{.last_eval_day = 2, .last_cnt = 10, .score = 0.8};
  SimSchedule schedule;
  const auto dec_res = evaluate_job(4, "obj-dec", &st, "STANDARD", std::int64_t{1024} * 1024, 3,
                                    pol, cm, schedule, 0);
  ASSERT_TRUE(dec_res.has_value()) << dec_res.error().message;
  const auto expected = ewma_update(0.8, 0, 2, 0.5);
  ASSERT_TRUE(expected.has_value());
  EXPECT_EQ(dec_res->k, 2);
  EXPECT_EQ(dec_res->score, *expected);
  EXPECT_EQ(st.last_cnt, 3);

  SimState st_day_ovf{.last_eval_day = -1, .last_cnt = 0, .score = 0.5};
  SimSchedule sched_ovf;
  EXPECT_FALSE(evaluate_job(std::numeric_limits<std::int64_t>::max(), "obj-ovf", &st_day_ovf,
                            "STANDARD", 1024, 1, pol, cm, sched_ovf, 0)
                   .has_value());

  SimState st_cnt_ovf{.last_eval_day = 0, .last_cnt = -1, .score = 0.5};
  EXPECT_FALSE(evaluate_job(1, "obj-ovf", &st_cnt_ovf, "STANDARD", 1024,
                            std::numeric_limits<std::int64_t>::max(), pol, cm, sched_ovf, 0)
                   .has_value());

  SimSchedule sched_min;
  sched_min.insert(0, 1);
  std::vector<std::int32_t> due;
  sched_min.pop_due(std::numeric_limits<std::int64_t>::min(), due);
  EXPECT_TRUE(due.empty());
  EXPECT_TRUE(sched_min.contains(0, 1));
}

TEST(FullSim, BuildPolicyDoesNotMutateBaseAndOverridesPositiveFieldsOnly) {
  const auto make_expected = []() {
    return Policy{
        .ewma_alpha = 0.3,
        .tiers =
            {
                Tier{.storage_class = "STANDARD", .also_matches = {"HOT"}, .min_score = 0.5},
                Tier{.storage_class = "COLD", .also_matches = {}, .min_score = 0.0},
            },
        .min_object_size_bytes = 4096,
        .defer_days = 2,
        .max_eval_horizon_days = 60,
    };
  };
  const Policy base = make_expected();

  const Candidate cand_override{
      .id = {},
      .alpha = 0.7,
      .theta = {0.9},
      .min_object_size_bytes = 0,
      .defer_days = 5,
      .max_eval_horizon_days = 120,
      .is_baseline = false,
  };
  const auto built = build_policy(base, cand_override);
  ASSERT_TRUE(built.has_value()) << built.error().message;
  EXPECT_EQ(built->ewma_alpha, 0.7);
  EXPECT_EQ(built->tiers[0].min_score, 0.9);
  EXPECT_EQ(built->tiers[1].min_score, 0.0);
  EXPECT_EQ(built->min_object_size_bytes, 0);
  EXPECT_EQ(built->defer_days, 5);
  EXPECT_EQ(built->max_eval_horizon_days, 120);
  EXPECT_EQ(base, make_expected());

  const Candidate cand_keep{
      .id = {},
      .alpha = 0.4,
      .theta = {0.8, 0.0},
      .min_object_size_bytes = 128,
      .defer_days = 0,
      .max_eval_horizon_days = 0,
      .is_baseline = false,
  };
  const auto built_keep = build_policy(base, cand_keep);
  ASSERT_TRUE(built_keep.has_value()) << built_keep.error().message;
  EXPECT_EQ(built_keep->defer_days, 2);
  EXPECT_EQ(built_keep->max_eval_horizon_days, 60);
  EXPECT_EQ(built_keep->min_object_size_bytes, 128);
  EXPECT_EQ(base, make_expected());

  const Candidate cand_bad_len{
      .id = {},
      .alpha = 0.4,
      .theta = {0.8, 0.2, 0.0},
      .min_object_size_bytes = 0,
      .defer_days = 0,
      .max_eval_horizon_days = 0,
      .is_baseline = false,
  };
  EXPECT_FALSE(build_policy(base, cand_bad_len).has_value());

  const Candidate cand_bad_order{
      .id = {},
      .alpha = 0.4,
      .theta = {0.2, 0.5},
      .min_object_size_bytes = 0,
      .defer_days = 0,
      .max_eval_horizon_days = 0,
      .is_baseline = false,
  };
  EXPECT_FALSE(build_policy(base, cand_bad_order).has_value());
}

TEST(FullSim, BuildCandidateListPutsBaselineFirstAndDeduplicates) {
  const auto make_expected = []() {
    return Policy{
        .ewma_alpha = 0.3,
        .tiers =
            {
                Tier{.storage_class = "STANDARD", .also_matches = {"HOT"}, .min_score = 0.5},
                Tier{.storage_class = "COLD", .also_matches = {}, .min_score = 0.0},
            },
        .min_object_size_bytes = 4096,
        .defer_days = 2,
        .max_eval_horizon_days = 60,
    };
  };
  const Policy base = make_expected();

  // Reversed ranking order with valid original IDs at m=123 and m=456 for identical alpha/theta.
  const std::vector<CandidateA> top_k{
      CandidateA{.id = format_candidate_id(0.8, std::vector<double>{0.2}, 123),
                 .alpha = 0.8,
                 .theta = {0.2},
                 .min_object_size_bytes = 123,
                 .feasible = true,
                 .violation = 0.0,
                 .feasible_test = true,
                 .train = {},
                 .test = {}},
      CandidateA{.id = format_candidate_id(0.5, std::vector<double>{0.6}, 123),
                 .alpha = 0.5,
                 .theta = {0.6},
                 .min_object_size_bytes = 123,
                 .feasible = true,
                 .violation = 0.0,
                 .feasible_test = true,
                 .train = {},
                 .test = {}},
      CandidateA{.id = format_candidate_id(0.5, std::vector<double>{0.6}, 456),
                 .alpha = 0.5,
                 .theta = {0.6},
                 .min_object_size_bytes = 456,
                 .feasible = true,
                 .violation = 0.0,
                 .feasible_test = true,
                 .train = {},
                 .test = {}},
      CandidateA{.id = format_candidate_id(0.3, std::vector<double>{0.5}, 123),
                 .alpha = 0.3,
                 .theta = {0.5},
                 .min_object_size_bytes = 123,
                 .feasible = true,
                 .violation = 0.0,
                 .feasible_test = true,
                 .train = {},
                 .test = {}},
  };

  const std::vector<Candidate> expected{
      Candidate{.id = format_candidate_id(0.3, std::vector<double>{0.5}, 4096),
                .alpha = 0.3,
                .theta = {0.5},
                .min_object_size_bytes = 4096,
                .defer_days = 2,
                .max_eval_horizon_days = 60,
                .is_baseline = true},
      Candidate{.id = format_candidate_id(0.8, std::vector<double>{0.2}, 0),
                .alpha = 0.8,
                .theta = {0.2},
                .min_object_size_bytes = 0,
                .defer_days = 2,
                .max_eval_horizon_days = 60,
                .is_baseline = false},
      Candidate{.id = format_candidate_id(0.5, std::vector<double>{0.6}, 0),
                .alpha = 0.5,
                .theta = {0.6},
                .min_object_size_bytes = 0,
                .defer_days = 2,
                .max_eval_horizon_days = 60,
                .is_baseline = false},
      Candidate{.id = format_candidate_id(0.3, std::vector<double>{0.5}, 0),
                .alpha = 0.3,
                .theta = {0.5},
                .min_object_size_bytes = 0,
                .defer_days = 2,
                .max_eval_horizon_days = 60,
                .is_baseline = false},
  };

  const std::vector<Candidate> list = build_candidate_list(base, top_k);
  EXPECT_EQ(base, make_expected());
  EXPECT_EQ(list, expected);

  // When baseline already has min_object_size_bytes == 0, matching top_k entry is deduplicated.
  Policy zero_base = base;
  zero_base.min_object_size_bytes = 0;
  const std::vector<Candidate> expected_zero{
      Candidate{.id = format_candidate_id(0.3, std::vector<double>{0.5}, 0),
                .alpha = 0.3,
                .theta = {0.5},
                .min_object_size_bytes = 0,
                .defer_days = 2,
                .max_eval_horizon_days = 60,
                .is_baseline = true},
      expected[1],
      expected[2],
  };
  const std::vector<Candidate> list_zero = build_candidate_list(zero_base, top_k);
  EXPECT_EQ(list_zero, expected_zero);
}
}  // namespace
}  // namespace tiering::algo
