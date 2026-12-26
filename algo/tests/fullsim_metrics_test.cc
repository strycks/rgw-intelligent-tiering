// SPDX-License-Identifier: LGPL-2.1-or-later
#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <vector>

#include "fullsim_test_helpers.h"
#include "tiering/algo/aggregate.h"
#include "tiering/algo/cost.h"
#include "tiering/algo/fullsim.h"
#include "tiering/policy.h"

namespace tiering::algo {
namespace {

using fullsim_test::double_bits;
using fullsim_test::load_aws_cost;
using fullsim_test::make_base_policy;
using fullsim_test::parse_hex_double;
using fullsim_test::require_opt;

TEST(FullSim, AccumulatesEvaluationJobCost) {
  CostModel cm = load_aws_cost();
  cm.evaluation.per_job = 25;
  const Policy base_pol = make_base_policy();

  Dataset ds;
  ds.config = DatasetConfig{.start_day = 0, .n_days = 10};
  ds.objects.push_back(Object{
      .id = "obj-sim-12",
      .index = 0,
      .label_class = {},
      .create_day = 0,
      .end_day = 10,
      .size = std::int64_t{1024} * 1024 * 1024,
      .accesses = {DayCount{.day = 0, .count = 1}, DayCount{.day = 2, .count = 1}},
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
      .record_details = false,
  };

  const auto out = run_candidate(ds, nullptr, cfg, cand);
  ASSERT_TRUE(out.has_value()) << out.error().message;
  ASSERT_GT(out->result.train.eval_jobs, 0);
  EXPECT_EQ(out->result.train.eval, static_cast<double>(out->result.train.eval_jobs * 25));
}

TEST(FullSim, ClassBreakdownMatchesGlobalMetricsAndPriority) {
  const CostModel cm = load_aws_cost();
  const Policy base_pol{
      .ewma_alpha = 0.5,
      .tiers =
          {
              Tier{.storage_class = "STANDARD", .also_matches = {}, .min_score = 0.5},
              Tier{.storage_class = "COLD", .also_matches = {}, .min_score = 0.0},
          },
      .min_object_size_bytes = 0,
      .defer_days = 1,
      .max_eval_horizon_days = 10,
  };

  const std::int64_t obj_size = 1048576;
  Dataset ds;
  ds.config = DatasetConfig{.start_day = 0, .n_days = 10};
  ds.objects.push_back(Object{
      .id = "obj_hot",
      .index = 0,
      .label_class = "hot_class",
      .create_day = 0,
      .end_day = 10,
      .size = obj_size,
      .accesses =
          {
              DayCount{.day = 0, .count = 10},
              DayCount{.day = 1, .count = 10},
              DayCount{.day = 2, .count = 10},
              DayCount{.day = 3, .count = 10},
          },
  });
  ds.objects.push_back(Object{
      .id = "obj_cold",
      .index = 1,
      .label_class = "cold_class",
      .create_day = 0,
      .end_day = 10,
      .size = obj_size,
      .accesses =
          {
              DayCount{.day = 0, .count = 1},
              DayCount{.day = 6, .count = 15},
              DayCount{.day = 7, .count = 15},
          },
  });

  const Candidate cand{
      .id = {},
      .alpha = 0.5,
      .theta = {0.5},
      .min_object_size_bytes = 0,
      .defer_days = 1,
      .max_eval_horizon_days = 10,
      .is_baseline = false,
  };
  const SimulationConfig cfg{
      .cost_model = &cm,
      .base_policy = base_pol,
      .warmup_days = 0,
      .split_day = 5,
      .initial_tier = 0,
      .initial_storage_class = "STANDARD",
      .labels = {{"obj_hot", "ignored_label"}},
      .record_details = false,
  };

  const auto out = run_candidate(ds, nullptr, cfg, cand);
  ASSERT_TRUE(out.has_value()) << out.error().message;
  const auto& res = out->result;

  ASSERT_EQ(res.by_class.size(), 2u);
  const auto& hot = res.by_class.at("hot_class");
  const auto& cold = res.by_class.at("cold_class");

  EXPECT_NEAR(hot.train.total + cold.train.total, res.train.total, 1e-6);
  EXPECT_NEAR(hot.train.storage + cold.train.storage, res.train.storage, 1e-6);
  EXPECT_NEAR(hot.train.access + cold.train.access, res.train.access, 1e-6);
  EXPECT_NEAR(hot.test.total + cold.test.total, res.test.total, 1e-6);
  EXPECT_GT(cold.test.cold_access_ratio[0], 0.0);
  EXPECT_EQ(hot.test.cold_access_ratio[0], 0.0);

  // Verify fallback to labels map, then "unlabeled".
  Dataset ds_lbl;
  ds_lbl.config = DatasetConfig{.start_day = 0, .n_days = 4};
  ds_lbl.objects.push_back(Object{.id = "own",
                                  .index = 0,
                                  .label_class = "c_own",
                                  .create_day = 0,
                                  .end_day = 4,
                                  .size = 4096,
                                  .accesses = {}});
  ds_lbl.objects.push_back(Object{.id = "lbl",
                                  .index = 1,
                                  .label_class = {},
                                  .create_day = 0,
                                  .end_day = 4,
                                  .size = 4096,
                                  .accesses = {}});
  ds_lbl.objects.push_back(Object{.id = "none",
                                  .index = 2,
                                  .label_class = {},
                                  .create_day = 0,
                                  .end_day = 4,
                                  .size = 4096,
                                  .accesses = {}});
  SimulationConfig cfg_lbl = cfg;
  cfg_lbl.split_day = 2;
  cfg_lbl.labels = {{"own", "wrong"}, {"lbl", "c_lbl"}};
  const auto out_lbl = run_candidate(ds_lbl, nullptr, cfg_lbl, cand);
  ASSERT_TRUE(out_lbl.has_value()) << out_lbl.error().message;
  EXPECT_TRUE(out_lbl->result.by_class.contains("c_own"));
  EXPECT_TRUE(out_lbl->result.by_class.contains("c_lbl"));
  EXPECT_TRUE(out_lbl->result.by_class.contains("unlabeled"));
  EXPECT_FALSE(out_lbl->result.by_class.contains("wrong"));
}

TEST(FullSim, SumsCollidingTransitionNames) {
  CostModel cm;
  cm.schema = std::string(kExpectedCostSchema);
  cm.source = "test";
  cm.unit = "cu";
  cm.media["ssd"] = Media{.io_per_gib = 100};
  const std::vector<std::string> tiers{"A", "B->C", "A->B", "C"};
  for (const std::string& t : tiers) {
    cm.tiers[t] = CostTier{
        .ref_class = t,
        .media = "ssd",
        .ec_k = 1,
        .ec_m = 0,
        .storage_per_gib_day = 10,
        .get_per_1000 = 0,
        .put_per_1000 = 0,
        .min_billable_bytes = 0,
        .latency_ms = 1,
    };
  }
  for (const std::string& from : tiers) {
    for (const std::string& to : tiers) {
      if (from != to) {
        cm.transitions.push_back(
            TransitionCost{.from = from, .to = to, .kind = "copy", .per_1000 = 100});
      }
    }
  }
  cm.init_derived();

  const Policy base_pol{
      .ewma_alpha = 0.5,
      .tiers =
          {
              Tier{.storage_class = "A", .also_matches = {}, .min_score = 3.0},
              Tier{.storage_class = "B->C", .also_matches = {}, .min_score = 2.0},
              Tier{.storage_class = "A->B", .also_matches = {}, .min_score = 1.0},
              Tier{.storage_class = "C", .also_matches = {}, .min_score = 0.0},
          },
      .min_object_size_bytes = 0,
      .defer_days = 1,
      .max_eval_horizon_days = 10,
  };

  Dataset ds;
  ds.config = DatasetConfig{.start_day = 0, .n_days = 5};
  ds.objects.push_back(Object{
      .id = "o1",
      .index = 0,
      .label_class = "same",
      .create_day = 0,
      .end_day = 5,
      .size = 1024,
      .accesses = {DayCount{.day = 0, .count = 4}},
  });
  ds.objects.push_back(Object{
      .id = "o2",
      .index = 1,
      .label_class = "same",
      .create_day = 0,
      .end_day = 5,
      .size = 1024,
      .accesses = {DayCount{.day = 0, .count = 2}},
  });

  const Candidate cand{
      .id = {},
      .alpha = 0.5,
      .theta = {3.0, 2.0, 1.0, 0.0},
      .min_object_size_bytes = 0,
      .defer_days = 1,
      .max_eval_horizon_days = 10,
      .is_baseline = false,
  };
  const SimulationConfig cfg{
      .cost_model = &cm,
      .base_policy = base_pol,
      .warmup_days = 0,
      .split_day = 4,
      .initial_tier = 0,
      .initial_storage_class = "A",
      .labels = {},
      .record_details = false,
  };

  const auto out = run_candidate(ds, nullptr, cfg, cand);
  ASSERT_TRUE(out.has_value()) << out.error().message;
  const auto& res = out->result;
  EXPECT_EQ(res.transitions.at("A->B->C"), 2);
  EXPECT_EQ(require_opt(res.train.transitions, "train.transitions").at("A->B->C"), 2);
  EXPECT_EQ(require_opt(res.by_class.at("same").train.transitions, "cls.train").at("A->B->C"), 2);
}

TEST(FullSim, BillsDayWith256ReadsWithoutTruncation) {
  const CostModel cm = load_aws_cost();
  const Policy base_pol = make_base_policy();

  Dataset ds;
  ds.config = DatasetConfig{.start_day = 0, .n_days = 3};
  ds.objects.push_back(Object{
      .id = "obj-256",
      .index = 0,
      .label_class = {},
      .create_day = 0,
      .end_day = 3,
      .size = std::int64_t{1024} * 1024,
      .accesses = {DayCount{.day = 0, .count = 256}},
  });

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
      .split_day = 3,
      .initial_tier = 0,
      .initial_storage_class = "STANDARD",
      .labels = {},
      .record_details = false,
  };

  const auto out = run_candidate(ds, nullptr, cfg, cand);
  ASSERT_TRUE(out.has_value()) << out.error().message;
  const double want_access = cm.access_cost(std::int64_t{1024} * 1024, "STANDARD", 256);
  EXPECT_EQ(double_bits(out->result.train.access), double_bits(want_access));
  EXPECT_EQ(out->result.train.mean_latency_ms, 10.0);
}

TEST(FullSim, AddsLargePerJobFeePerJobRatherThanMultiplying) {
  CostModel cm = load_aws_cost();
  cm.evaluation.per_job = 4503599627370497;
  const Policy base_pol = make_base_policy();

  Dataset ds;
  ds.config = DatasetConfig{.start_day = 0, .n_days = 7};
  ds.objects.push_back(Object{
      .id = "obj-fee",
      .index = 0,
      .label_class = {},
      .create_day = 0,
      .end_day = 7,
      .size = std::int64_t{1024} * 1024,
      .accesses =
          {
              DayCount{.day = 0, .count = 1},
              DayCount{.day = 1, .count = 1},
              DayCount{.day = 2, .count = 1},
              DayCount{.day = 3, .count = 1},
              DayCount{.day = 4, .count = 1},
              DayCount{.day = 5, .count = 1},
          },
  });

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
      .split_day = 7,
      .initial_tier = 0,
      .initial_storage_class = "STANDARD",
      .labels = {},
      .record_details = false,
  };

  const auto out = run_candidate(ds, nullptr, cfg, cand);
  ASSERT_TRUE(out.has_value()) << out.error().message;
  ASSERT_EQ(out->result.train.eval_jobs, 6);
  // Sequential addition rounds differently from 6.0 * per_job at 2^52 + 1.
  EXPECT_EQ(double_bits(out->result.train.eval),
            double_bits(parse_hex_double("0x1.8000000000001p+54")));
  EXPECT_NE(double_bits(out->result.train.eval),
            double_bits(parse_hex_double("0x1.8000000000002p+54")));
}

TEST(FullSim, RecordsDetailedHistoryForMultipleObjects) {
  const CostModel cm = load_aws_cost();
  const Policy base_pol = make_base_policy();

  Dataset ds;
  ds.config = DatasetConfig{.start_day = 0, .n_days = 6};
  ds.objects.push_back(Object{
      .id = "obj-0",
      .index = 0,
      .label_class = {},
      .create_day = 0,
      .end_day = 6,
      .size = std::int64_t{1024} * 1024 * 1024,
      .accesses = {DayCount{.day = 0, .count = 1}, DayCount{.day = 2, .count = 1}},
  });
  ds.objects.push_back(Object{
      .id = "obj-1",
      .index = 1,
      .label_class = {},
      .create_day = 0,
      .end_day = 6,
      .size = std::int64_t{1024} * 1024 * 1024,
      .accesses = {DayCount{.day = 0, .count = 1}, DayCount{.day = 3, .count = 2}},
  });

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
      .split_day = 6,
      .initial_tier = 0,
      .initial_storage_class = "STANDARD",
      .labels = {},
      .record_details = true,
  };

  const auto out = run_candidate(ds, nullptr, cfg, cand);
  ASSERT_TRUE(out.has_value()) << out.error().message;
  const auto& hist = require_opt(out->history, "history");

  EXPECT_EQ(hist.job_days.at(0), (std::vector<std::int64_t>{1, 3, 4}));
  EXPECT_EQ(hist.k_by_day.at(0).at(1), 1);
  EXPECT_EQ(hist.k_by_day.at(0).at(3), 2);
  EXPECT_EQ(hist.k_by_day.at(0).at(4), 1);

  EXPECT_EQ(hist.job_days.at(1), (std::vector<std::int64_t>{1, 4}));
  EXPECT_EQ(hist.k_by_day.at(1).at(1), 1);
  EXPECT_EQ(hist.k_by_day.at(1).at(4), 3);
  EXPECT_EQ(hist.tier_by_day.at(1).at(0), "STANDARD");
  EXPECT_EQ(hist.tier_by_day.at(1).at(1), "COLD");
}
}  // namespace
}  // namespace tiering::algo
