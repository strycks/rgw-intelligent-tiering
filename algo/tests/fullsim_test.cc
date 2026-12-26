// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/algo/fullsim.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <vector>

#include "fullsim_test_helpers.h"
#include "test_oracle.h"
#include "tiering/algo/aggregate.h"
#include "tiering/algo/cost.h"
#include "tiering/ewma.h"
#include "tiering/policy.h"

namespace tiering::algo {
namespace {

using fullsim_test::load_aws_cost;
using fullsim_test::make_base_policy;
using fullsim_test::require_opt;

TEST(FullSim, ScheduleReplicationAndTransitions) {
  const CostModel cm = load_aws_cost();
  const Policy base_pol = make_base_policy();

  Dataset ds;
  ds.config = DatasetConfig{.start_day = 0, .n_days = 10};
  ds.objects.push_back(Object{
      .id = "obj-sim-01",
      .index = 0,
      .label_class = {},
      .create_day = 0,
      .end_day = 10,
      .size = std::int64_t{1024} * 1024 * 1024,
      .accesses = {DayCount{.day = 0, .count = 1}},
  });

  const Candidate cand{
      .id = {},
      .alpha = 0.5,
      .theta = {1.0, 0.25, 0.0},
      .min_object_size_bytes = 0,
      .defer_days = 1,
      .max_eval_horizon_days = 365,
      .is_baseline = false,
  };
  const SimulationConfig cfg{
      .cost_model = &cm,
      .base_policy = base_pol,
      .warmup_days = 0,
      .split_day = 10,
      .initial_tier = 0,
      .initial_storage_class = "STANDARD",
      .labels = {},
      .record_details = true,
  };

  const auto out = run_candidate(ds, nullptr, cfg, cand);
  ASSERT_TRUE(out.has_value()) << out.error().message;
  ASSERT_TRUE(out->history.has_value());
  const auto& hist = require_opt(out->history, "history");

  const auto exp_s1 = ewma_update(0.0, 1, 1, 0.5);
  ASSERT_TRUE(exp_s1.has_value());
  EXPECT_EQ(hist.score_by_day.at(0).at(1), *exp_s1);

  const auto exp_next1 = next_eval_day(base_pol, *exp_s1, 1, 1);
  ASSERT_TRUE(exp_next1.has_value() && exp_next1->has_value());
  EXPECT_EQ(require_opt(*exp_next1, "next_eval_day"), 3);

  const auto exp_s4 = ewma_update(*exp_s1, 0, 3, 0.5);
  ASSERT_TRUE(exp_s4.has_value());
  EXPECT_EQ(hist.score_by_day.at(0).at(4), *exp_s4);

  EXPECT_EQ(hist.tier_by_day.at(0).at(0), "STANDARD");
  for (std::int64_t d = 1; d <= 3; ++d) {
    EXPECT_EQ(hist.tier_by_day.at(0).at(d), "COLD") << "day " << d;
  }
  for (std::int64_t d = 4; d < 10; ++d) {
    EXPECT_EQ(hist.tier_by_day.at(0).at(d), "GLACIER") << "day " << d;
  }

  EXPECT_EQ(out->result.transitions.at("STANDARD->COLD"), 1);
  EXPECT_EQ(out->result.transitions.at("COLD->GLACIER"), 1);
  EXPECT_EQ(out->result.transitions.size(), 2u);
}

TEST(FullSim, DemotionOneDayLaterThanDailyOracle) {
  const CostModel cm = load_aws_cost();
  const Policy base_pol = make_base_policy();
  const std::vector<std::string> tiers{"STANDARD", "COLD", "GLACIER"};
  const std::vector<double> theta{1.0, 0.25};

  Dataset ds;
  ds.config = DatasetConfig{.start_day = 0, .n_days = 10};
  ds.objects.push_back(Object{
      .id = "obj-sim-02",
      .index = 0,
      .label_class = {},
      .create_day = 0,
      .end_day = 10,
      .size = std::int64_t{1024} * 1024 * 1024,
      .accesses = {DayCount{.day = 0, .count = 1}},
  });

  // Daily oracle enters GLACIER on day 3 (present in [0, 4), absent in [0, 3)).
  const auto oracle_3 = simulate_window_oracle(ds, cm, tiers, 0, 0.5, theta, 0, 0, 3);
  const auto oracle_4 = simulate_window_oracle(ds, cm, tiers, 0, 0.5, theta, 0, 0, 4);
  ASSERT_TRUE(oracle_3.has_value()) << oracle_3.error().message;
  ASSERT_TRUE(oracle_4.has_value()) << oracle_4.error().message;
  EXPECT_FALSE(require_opt(oracle_3->transitions, "oracle_3").contains("COLD->GLACIER"));
  EXPECT_EQ(require_opt(oracle_4->transitions, "oracle_4").at("COLD->GLACIER"), 1);

  const Candidate cand{
      .id = {},
      .alpha = 0.5,
      .theta = {1.0, 0.25, 0.0},
      .min_object_size_bytes = 0,
      .defer_days = 1,
      .max_eval_horizon_days = 365,
      .is_baseline = false,
  };
  const SimulationConfig cfg{
      .cost_model = &cm,
      .base_policy = base_pol,
      .warmup_days = 0,
      .split_day = 10,
      .initial_tier = 0,
      .initial_storage_class = "STANDARD",
      .labels = {},
      .record_details = true,
  };

  const auto out = run_candidate(ds, nullptr, cfg, cand);
  ASSERT_TRUE(out.has_value()) << out.error().message;
  const auto& hist = require_opt(out->history, "history");
  EXPECT_EQ(hist.tier_by_day.at(0).at(3), "COLD");
  EXPECT_EQ(hist.tier_by_day.at(0).at(4), "GLACIER");
}

TEST(FullSim, PromotionAfterIdleAccessInLastTier) {
  const CostModel cm = load_aws_cost();
  const Policy base_pol = make_base_policy();

  Dataset ds;
  ds.config = DatasetConfig{.start_day = 0, .n_days = 15};
  ds.objects.push_back(Object{
      .id = "obj-sim-03",
      .index = 0,
      .label_class = {},
      .create_day = 0,
      .end_day = 15,
      .size = std::int64_t{1024} * 1024 * 1024,
      .accesses = {DayCount{.day = 0, .count = 1}, DayCount{.day = 10, .count = 1}},
  });

  const Candidate cand{
      .id = {},
      .alpha = 0.5,
      .theta = {1.0, 0.25, 0.0},
      .min_object_size_bytes = 0,
      .defer_days = 1,
      .max_eval_horizon_days = 365,
      .is_baseline = false,
  };
  const SimulationConfig cfg{
      .cost_model = &cm,
      .base_policy = base_pol,
      .warmup_days = 0,
      .split_day = 15,
      .initial_tier = 0,
      .initial_storage_class = "STANDARD",
      .labels = {},
      .record_details = true,
  };

  const auto out = run_candidate(ds, nullptr, cfg, cand);
  ASSERT_TRUE(out.has_value()) << out.error().message;
  const auto& hist = require_opt(out->history, "history");

  bool has_day_11 = false;
  for (const std::int64_t jd : hist.job_days.at(0)) {
    EXPECT_FALSE(jd >= 5 && jd <= 10) << "unexpected job at day " << jd;
    if (jd == 11) {
      has_day_11 = true;
    }
  }
  ASSERT_TRUE(has_day_11);
  EXPECT_EQ(hist.k_by_day.at(0).at(11), 7);

  const auto exp_s11 = ewma_update(0.0625, 1, 7, 0.5);
  ASSERT_TRUE(exp_s11.has_value());
  EXPECT_EQ(hist.score_by_day.at(0).at(11), *exp_s11);
  EXPECT_EQ(hist.tier_by_day.at(0).at(11), "COLD");
}

TEST(FullSim, TooSmallBlocksTransitionAndDefers) {
  const CostModel cm = load_aws_cost();
  const Policy base_pol = make_base_policy();

  Dataset ds;
  ds.config = DatasetConfig{.start_day = 0, .n_days = 10};
  ds.objects.push_back(Object{
      .id = "obj-sim-04",
      .index = 0,
      .label_class = {},
      .create_day = 0,
      .end_day = 10,
      .size = 1000,
      .accesses = {DayCount{.day = 0, .count = 1}},
  });

  const Candidate cand{
      .id = {},
      .alpha = 0.5,
      .theta = {1.0, 0.25, 0.0},
      .min_object_size_bytes = 1048576,
      .defer_days = 1,
      .max_eval_horizon_days = 365,
      .is_baseline = false,
  };
  const SimulationConfig cfg{
      .cost_model = &cm,
      .base_policy = base_pol,
      .warmup_days = 0,
      .split_day = 10,
      .initial_tier = 0,
      .initial_storage_class = "STANDARD",
      .labels = {},
      .record_details = true,
  };

  const auto out = run_candidate(ds, nullptr, cfg, cand);
  ASSERT_TRUE(out.has_value()) << out.error().message;
  EXPECT_GT(out->result.jobs_by_path.too_small, 0);
  const auto& hist = require_opt(out->history, "history");
  for (std::int64_t d = 0; d < 10; ++d) {
    EXPECT_EQ(hist.tier_by_day.at(0).at(d), "STANDARD") << "day " << d;
  }
  EXPECT_EQ(hist.next_day_by_day.at(0).at(1), 2);
}

TEST(FullSim, ConsecutiveAccessesEvaluateDailyWithKEqual1) {
  const CostModel cm = load_aws_cost();
  const Policy base_pol = make_base_policy();

  Dataset ds;
  ds.config = DatasetConfig{.start_day = 0, .n_days = 10};
  ds.objects.push_back(Object{
      .id = "obj-sim-05",
      .index = 0,
      .label_class = {},
      .create_day = 0,
      .end_day = 10,
      .size = std::int64_t{1024} * 1024 * 1024,
      .accesses =
          {
              DayCount{.day = 0, .count = 1},
              DayCount{.day = 1, .count = 1},
              DayCount{.day = 2, .count = 1},
              DayCount{.day = 3, .count = 1},
              DayCount{.day = 4, .count = 1},
          },
  });

  const Candidate cand{
      .id = {},
      .alpha = 0.5,
      .theta = {1.0, 0.25, 0.0},
      .min_object_size_bytes = 0,
      .defer_days = 1,
      .max_eval_horizon_days = 365,
      .is_baseline = false,
  };
  const SimulationConfig cfg{
      .cost_model = &cm,
      .base_policy = base_pol,
      .warmup_days = 0,
      .split_day = 10,
      .initial_tier = 0,
      .initial_storage_class = "STANDARD",
      .labels = {},
      .record_details = true,
  };

  const auto out = run_candidate(ds, nullptr, cfg, cand);
  ASSERT_TRUE(out.has_value()) << out.error().message;
  const auto& hist = require_opt(out->history, "history");

  for (std::int64_t d = 1; d <= 5; ++d) {
    bool found = false;
    for (const std::int64_t jd : hist.job_days.at(0)) {
      if (jd == d) {
        found = true;
        break;
      }
    }
    EXPECT_TRUE(found) << "missing job on day " << d;
    EXPECT_EQ(hist.k_by_day.at(0).at(d), 1) << "day " << d;
  }
}

TEST(FullSim, DeduplicatesScheduleEntryAndAccessHintOnSameDay) {
  const CostModel cm = load_aws_cost();
  const Policy base_pol = make_base_policy();

  Dataset ds;
  ds.config = DatasetConfig{.start_day = 0, .n_days = 10};
  ds.objects.push_back(Object{
      .id = "obj-sim-09",
      .index = 0,
      .label_class = {},
      .create_day = 0,
      .end_day = 10,
      .size = std::int64_t{1024} * 1024 * 1024,
      .accesses = {DayCount{.day = 0, .count = 1}, DayCount{.day = 3, .count = 1}},
  });

  const Candidate cand{
      .id = {},
      .alpha = 0.5,
      .theta = {1.0, 0.25, 0.0},
      .min_object_size_bytes = 0,
      .defer_days = 1,
      .max_eval_horizon_days = 365,
      .is_baseline = false,
  };
  const SimulationConfig cfg{
      .cost_model = &cm,
      .base_policy = base_pol,
      .warmup_days = 0,
      .split_day = 10,
      .initial_tier = 0,
      .initial_storage_class = "STANDARD",
      .labels = {},
      .record_details = true,
  };

  const auto out = run_candidate(ds, nullptr, cfg, cand);
  ASSERT_TRUE(out.has_value()) << out.error().message;

  int day4_count = 0;
  for (const std::int64_t jd : require_opt(out->history, "history").job_days.at(0)) {
    if (jd == 4) {
      ++day4_count;
    }
  }
  EXPECT_EQ(day4_count, 1);
}

TEST(FullSim, DirectMultiTierJumpVersusStepwiseOracle) {
  const CostModel cm = load_aws_cost();
  const Policy base_pol{
      .ewma_alpha = 0.5,
      .tiers =
          {
              Tier{.storage_class = "STANDARD", .also_matches = {}, .min_score = 1.5},
              Tier{.storage_class = "COLD", .also_matches = {}, .min_score = 0.9},
              Tier{.storage_class = "GLACIER", .also_matches = {}, .min_score = 0.0},
          },
      .min_object_size_bytes = 0,
      .defer_days = 1,
      .max_eval_horizon_days = 365,
  };

  Dataset ds;
  ds.config = DatasetConfig{.start_day = 0, .n_days = 10};
  ds.objects.push_back(Object{
      .id = "obj-sim-10",
      .index = 0,
      .label_class = {},
      .create_day = 0,
      .end_day = 10,
      .size = std::int64_t{1024} * 1024 * 1024,
      .accesses = {DayCount{.day = 0, .count = 4}},
  });

  const Candidate cand{
      .id = {},
      .alpha = 0.5,
      .theta = {1.5, 0.9, 0.0},
      .min_object_size_bytes = 0,
      .defer_days = 1,
      .max_eval_horizon_days = 365,
      .is_baseline = false,
  };
  const SimulationConfig cfg{
      .cost_model = &cm,
      .base_policy = base_pol,
      .warmup_days = 0,
      .split_day = 10,
      .initial_tier = 0,
      .initial_storage_class = "STANDARD",
      .labels = {},
      .record_details = false,
  };

  const auto out = run_candidate(ds, nullptr, cfg, cand);
  ASSERT_TRUE(out.has_value()) << out.error().message;
  EXPECT_FALSE(out->history.has_value());
  EXPECT_EQ(out->result.transitions.at("STANDARD->GLACIER"), 1);
  EXPECT_FALSE(out->result.transitions.contains("STANDARD->COLD"));
  EXPECT_FALSE(out->result.transitions.contains("COLD->GLACIER"));

  const std::vector<std::string> tiers{"STANDARD", "COLD", "GLACIER"};
  const std::vector<double> theta{1.5, 0.9};
  const auto oracle = simulate_window_oracle(ds, cm, tiers, 0, 0.5, theta, 0, 0, 10);
  ASSERT_TRUE(oracle.has_value()) << oracle.error().message;
  std::int64_t oracle_moves = 0;
  for (const auto& [pair, cnt] : require_opt(oracle->transitions, "oracle")) {
    (void)pair;
    oracle_moves += cnt;
  }
  EXPECT_EQ(oracle_moves, 2);
}

TEST(FullSim, DeletedObjectIsSkippedAndEntryConsumed) {
  const CostModel cm = load_aws_cost();
  const Policy base_pol = make_base_policy();

  Dataset ds;
  ds.config = DatasetConfig{.start_day = 0, .n_days = 10};
  ds.objects.push_back(Object{
      .id = "obj-del",
      .index = 0,
      .label_class = {},
      .create_day = 0,
      .end_day = 3,
      .size = std::int64_t{1024} * 1024,
      .accesses = {DayCount{.day = 0, .count = 1}, DayCount{.day = 2, .count = 5}},
  });

  const Candidate cand{
      .id = {},
      .alpha = 0.5,
      .theta = {1.0, 0.25, 0.0},
      .min_object_size_bytes = 0,
      .defer_days = 1,
      .max_eval_horizon_days = 365,
      .is_baseline = false,
  };
  const SimulationConfig cfg{
      .cost_model = &cm,
      .base_policy = base_pol,
      .warmup_days = 0,
      .split_day = 10,
      .initial_tier = 0,
      .initial_storage_class = "STANDARD",
      .labels = {},
      .record_details = true,
  };

  const auto out = run_candidate(ds, nullptr, cfg, cand);
  ASSERT_TRUE(out.has_value()) << out.error().message;
  for (const std::int64_t jd : require_opt(out->history, "history").job_days.at(0)) {
    EXPECT_LT(jd, 3);
  }
  EXPECT_EQ(out->result.final_tier_fraction, (std::vector<double>{0.0, 0.0, 0.0}));
}
}  // namespace
}  // namespace tiering::algo
