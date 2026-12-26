// SPDX-License-Identifier: LGPL-2.1-or-later
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "temp_dir.h"
#include "tiering/algo/aggregate.h"
#include "tiering/algo/artifact.h"
#include "tiering/algo/config.h"
#include "tiering/algo/cost.h"
#include "tiering/algo/report.h"
#include "tiering/file_io.h"
#include "tiering/policy.h"
#include "tiering/policy_json.h"
#include "tiering/strict_json.h"

namespace tiering::algo {
namespace {

using ::testing::HasSubstr;

Policy default_test_policy() {
  Policy p;
  p.ewma_alpha = 0.5;
  p.tiers = {
      Tier{.storage_class = "STANDARD", .also_matches = {}, .min_score = 1.0},
      Tier{.storage_class = "COLD", .also_matches = {}, .min_score = 0.25},
      Tier{.storage_class = "GLACIER", .also_matches = {}, .min_score = 0.0},
  };
  p.min_object_size_bytes = 0;
  p.defer_days = 3;
  p.max_eval_horizon_days = 180;
  return p;
}

WindowMetrics make_wm(double total, std::vector<double> cold, double mean_latency_ms = 0.0) {
  WindowMetrics wm;
  wm.total = total;
  wm.cold_access_ratio = std::move(cold);
  wm.mean_latency_ms = mean_latency_ms;
  return wm;
}

WindowMetrics make_wm_a(double total, std::vector<double> cold, std::vector<double> tier_fraction) {
  WindowMetrics wm;
  wm.total = total;
  wm.cold_access_ratio = std::move(cold);
  wm.tier_fraction = std::move(tier_fraction);
  return wm;
}

LayerAMetrics make_layer_a(double train_total, std::vector<double> train_cold,
                           std::vector<double> train_frac, double test_total,
                           std::vector<double> test_cold, std::vector<double> test_frac) {
  return LayerAMetrics{
      .train = make_wm_a(train_total, std::move(train_cold), std::move(train_frac)),
      .test = make_wm_a(test_total, std::move(test_cold), std::move(test_frac)),
  };
}

CandidateB make_cand_b(std::string id, double alpha, std::vector<double> theta) {
  CandidateB c;
  c.id = std::move(id);
  c.alpha = alpha;
  c.theta = std::move(theta);
  c.jobs_by_path = {{"recalc", 1}};
  return c;
}

FullData make_full(std::vector<std::string> tiers, std::vector<CandidateB> cands) {
  FullData full;
  full.schema = std::string(kSchemaFullV3);
  full.category = Category{.name = "4KiB", .size_bytes = 4096};
  full.tiers = std::move(tiers);
  full.initial_tier = "STANDARD";
  full.candidates = std::move(cands);
  return full;
}

TEST(Report, ProposesFeasiblePolicyAndWritesProposalFiles) {
  const Policy base_pol = default_test_policy();
  CandidateB cand_b = make_cand_b("a=0.2;t=0.8,0.15;m=1048576", 0.2, {0.8, 0.15});
  cand_b.min_object_size_bytes = 1048576;
  cand_b.feasible = true;
  cand_b.feasible_test = true;
  cand_b.train = make_wm(500.0, {0.02, 0.01}, 30.0);
  cand_b.test = make_wm(250.0, {0.02, 0.01}, 30.0);
  cand_b.layer_a =
      make_layer_a(500.0, {0.02, 0.01}, {0.7, 0.2, 0.1}, 250.0, {0.02, 0.01}, {0.7, 0.2, 0.1});

  const FullData full = make_full({"STANDARD", "COLD", "GLACIER"}, {cand_b});

  const auto res = propose(nullptr, full, base_pol);
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->data.status, "FEASIBLE");
  ASSERT_TRUE(res->policy.has_value());
  const Policy prop_pol = res->policy.value_or(Policy{});
  EXPECT_TRUE(validate_policy(prop_pol).has_value());
  EXPECT_EQ(prop_pol.defer_days, 3);
  EXPECT_EQ(prop_pol.max_eval_horizon_days, 180);
  EXPECT_EQ(prop_pol.min_object_size_bytes, 1048576);
  EXPECT_DOUBLE_EQ(prop_pol.ewma_alpha, 0.2);
  EXPECT_DOUBLE_EQ(prop_pol.tiers[0].min_score, 0.8);
  EXPECT_DOUBLE_EQ(prop_pol.tiers[1].min_score, 0.15);
  EXPECT_DOUBLE_EQ(prop_pol.tiers[2].min_score, 0.0);

  TempDir tmp("report_cfg_02");
  ASSERT_TRUE(write_proposal(tmp.path(), res->data, &prop_pol).has_value());

  const auto read_prop =
      read_artifact<ProposalData>(tmp.path() / "proposal.json", kSchemaProposalV2);
  ASSERT_TRUE(read_prop.has_value()) << read_prop.error().message;
  EXPECT_EQ(read_prop->status, "FEASIBLE");
  EXPECT_EQ(read_prop->chosen_id, std::optional<std::string>(cand_b.id));

  const auto pol_text = read_file(tmp.path() / "proposed_policy.json");
  ASSERT_TRUE(pol_text.has_value());
  const auto pol_doc = parse_strict_json(*pol_text, /*allow_null=*/false);
  ASSERT_TRUE(pol_doc.has_value()) << pol_doc.error().message;
  const auto read_pol = parse_policy(*pol_doc);
  ASSERT_TRUE(read_pol.has_value()) << read_pol.error().message;
  EXPECT_TRUE(validate_policy(*read_pol).has_value());
}

TEST(Report, ReturnsNoFeasibleCandidateSortedByViolation) {
  const Policy base_pol = default_test_policy();
  CandidateB c1 = make_cand_b("c1", 0.5, {0.8, 0.2});
  c1.feasible = false;
  c1.violation = 15.0;
  c1.train = make_wm(100.0, {0.02, 0.01}, 65.0);
  c1.test = make_wm(50.0, {0.02, 0.01}, 65.0);
  c1.layer_a =
      make_layer_a(100.0, {0.02, 0.01}, {0.7, 0.2, 0.1}, 50.0, {0.02, 0.01}, {0.7, 0.2, 0.1});

  CandidateB c2 = c1;
  c2.id = "c2";
  c2.alpha = 0.3;
  c2.theta = {0.7, 0.1};
  c2.violation = 5.0;
  c2.train = make_wm(120.0, {0.02, 0.01}, 55.0);
  c2.test = make_wm(60.0, {0.02, 0.01}, 55.0);

  const FullData full = make_full({"STANDARD", "COLD", "GLACIER"}, {c1, c2});

  const auto res = propose(nullptr, full, base_pol);
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->data.status, "NO_FEASIBLE_CANDIDATE");
  EXPECT_FALSE(res->data.chosen_id.has_value());
  EXPECT_FALSE(res->data.chosen.has_value());
  EXPECT_FALSE(res->policy.has_value());
  ASSERT_EQ(res->data.top_violators.size(), 2U);
  EXPECT_EQ(res->data.top_violators[0].id, "c2");
  EXPECT_EQ(res->data.top_violators[1].id, "c1");
}

TEST(Report, ProposePrefersFeasibleComputesParetoAndStability) {
  const Policy base_pol = default_test_policy();
  CandidateB c_infeas_1 = make_cand_b("infeas_1", 0.5, {0.8, 0.2});
  c_infeas_1.violation = 10.0;
  c_infeas_1.train = make_wm(50.0, {0.1});
  c_infeas_1.test = make_wm(60.0, {});
  c_infeas_1.layer_a = make_layer_a(50.0, {0.1}, {0.7, 0.2, 0.1}, 60.0, {0.1}, {0.7, 0.2, 0.1});

  CandidateB c_infeas_2 = make_cand_b("infeas_2", 0.5, {0.8, 0.2});
  c_infeas_2.violation = 2.0;
  c_infeas_2.train = make_wm(80.0, {0.05});
  c_infeas_2.test = make_wm(90.0, {});
  c_infeas_2.layer_a = make_layer_a(80.0, {0.05}, {0.7, 0.2, 0.1}, 90.0, {0.05}, {0.7, 0.2, 0.1});

  CandidateB c_feas_1 = make_cand_b("feas_1", 0.2, {0.8, 0.2});
  c_feas_1.feasible = true;
  c_feas_1.train = make_wm(100.0, {0.03});
  c_feas_1.test = make_wm(110.0, {});
  c_feas_1.layer_a = make_layer_a(100.0, {0.03}, {0.7, 0.2, 0.1}, 110.0, {0.03}, {0.7, 0.2, 0.1});

  CandidateB c_feas_2 = make_cand_b("feas_2", 0.5, {0.8, 0.2});
  c_feas_2.feasible = true;
  c_feas_2.train = make_wm(100.0, {0.02});
  c_feas_2.test = make_wm(105.0, {});
  c_feas_2.layer_a = make_layer_a(100.0, {0.02}, {0.7, 0.2, 0.1}, 105.0, {0.02}, {0.7, 0.2, 0.1});

  const FullData full =
      make_full({"STANDARD", "COLD", "GLACIER"}, {c_infeas_1, c_infeas_2, c_feas_1, c_feas_2});

  const auto res = propose(nullptr, full, base_pol);
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->data.status, "FEASIBLE");
  EXPECT_EQ(res->data.chosen_id, std::optional<std::string>("feas_1"));
  ASSERT_TRUE(res->policy.has_value());
  ASSERT_TRUE(res->data.chosen_gap.has_value());
  const ChosenGap gap = res->data.chosen_gap.value_or(ChosenGap{});
  EXPECT_DOUBLE_EQ(gap.train_total, 100.0);
  EXPECT_DOUBLE_EQ(gap.test_total, 110.0);
  EXPECT_EQ(res->data.pareto, (std::vector<std::string>{"infeas_1", "infeas_2", "feas_2"}));
  EXPECT_EQ(res->data.stability.k, 4);
}

TEST(Report, ProposePreservesOrderOnExactTiesAndAveragesRanksForSpearman) {
  const Policy base_pol = default_test_policy();
  // Exact tie across all comparison keys: stable_sort must keep the first input element.
  CandidateB first = make_cand_b("first_input", 0.2, {0.8, 0.2});
  first.feasible = true;
  first.train = make_wm(100.0, {0.01, 0.01});
  first.test = make_wm(10.0, {0.01, 0.01});
  first.layer_a =
      make_layer_a(100.0, {0.01, 0.01}, {0.7, 0.2, 0.1}, 10.0, {0.01, 0.01}, {0.7, 0.2, 0.1});

  CandidateB second = first;
  second.id = "second_input";

  CandidateB third = first;
  third.id = "third";
  third.alpha = 0.3;
  third.train.total = 200.0;
  third.test.total = 30.0;

  CandidateB fourth = first;
  fourth.id = "fourth";
  fourth.alpha = 0.4;
  fourth.train.total = 300.0;
  fourth.test.total = 20.0;

  // Use >16 elements so an unstable introsort (median-of-three pivot) swaps equal keys.
  std::vector<CandidateB> cands;
  for (int i = 0; i < 32; ++i) {
    CandidateB dup = first;
    dup.id = "z_" + std::to_string(40 - i);
    dup.train.total = 100.0;
    dup.test.total = 10.0 + static_cast<double>(i);
    cands.push_back(std::move(dup));
  }
  cands[0].id = "first_input";
  cands[15].id = "second_input";
  cands[31].train.total = 200.0;
  cands.push_back(third);
  cands.push_back(fourth);

  const FullData full_ties = make_full({"STANDARD", "COLD", "GLACIER"}, cands);
  const auto res_ties = propose(nullptr, full_ties, base_pol);
  ASSERT_TRUE(res_ties.has_value()) << res_ties.error().message;
  EXPECT_EQ(res_ties->data.chosen_id, std::optional<std::string>("first_input"));

  // For train=[100,100,200,300] -> ranks [1.5,1.5,3,4],
  // test=[10,10,30,20] -> ranks [1.5,1.5,4,3]: Pearson = 3.5 / 4.5 = 7/9.
  const FullData full_ranks =
      make_full({"STANDARD", "COLD", "GLACIER"}, {first, second, third, fourth});
  const auto res_ranks = propose(nullptr, full_ranks, base_pol);
  ASSERT_TRUE(res_ranks.has_value()) << res_ranks.error().message;
  ASSERT_TRUE(res_ranks->data.stability.spearman.has_value());
  EXPECT_NEAR(res_ranks->data.stability.spearman.value_or(0.0), 7.0 / 9.0, 1e-12);
}

TEST(Report, StabilitySpearmanIsNullForTiedTrainOrSingleCandidate) {
  const Policy base_pol = default_test_policy();
  std::vector<CandidateB> cands;
  cands.reserve(10);
  for (int i = 0; i < 10; ++i) {
    CandidateB c = make_cand_b("cand_" + std::to_string(i), 0.5, {0.5});
    c.is_baseline = (i == 0);
    c.feasible = true;
    c.train = make_wm(100.0, {0.01});
    c.test = make_wm(50.0 + static_cast<double>(i), {0.01});
    c.layer_a =
        make_layer_a(100.0, {0.01}, {0.5, 0.5}, 50.0 + static_cast<double>(i), {0.01}, {0.5, 0.5});
    cands.push_back(std::move(c));
  }

  FullData full = make_full({"STANDARD", "COLD"}, std::move(cands));
  const auto res = propose(nullptr, full, base_pol);
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->data.stability.k, 10);
  EXPECT_FALSE(res->data.stability.spearman.has_value());
  EXPECT_EQ(res->data.train_ties_with_chosen, std::optional<std::int64_t>(9));

  full.candidates.resize(1);
  const auto res1 = propose(nullptr, full, base_pol);
  ASSERT_TRUE(res1.has_value()) << res1.error().message;
  EXPECT_EQ(res1->data.stability.k, 1);
  EXPECT_FALSE(res1->data.stability.spearman.has_value());
}

TEST(Report, WriteProposalRejectsStaleAndUnstatablePolicyFile) {
  TempDir tmp("report_prop_04");
  const auto pol_link = tmp.path() / "proposed_policy.json";
  std::filesystem::create_symlink(pol_link, pol_link);

  CandidateB cand = make_cand_b(format_candidate_id(0.5, std::vector<double>{1.0}, 0), 0.5, {1.0});
  cand.is_baseline = true;
  cand.feasible = false;
  cand.violation = 5.0;
  cand.train = make_wm(100.0, {0.1});
  cand.test = make_wm(50.0, {0.1});
  cand.layer_a = make_layer_a(100.0, {0.1}, {0.8, 0.2}, 50.0, {0.1}, {0.8, 0.2});

  const FullData full = make_full({"STANDARD", "COLD"}, {cand});
  Policy base_pol;
  base_pol.ewma_alpha = 0.5;
  base_pol.tiers = {Tier{.storage_class = "STANDARD", .also_matches = {}, .min_score = 1.0},
                    Tier{.storage_class = "COLD", .also_matches = {}, .min_score = 0.0}};
  base_pol.defer_days = 1;
  base_pol.max_eval_horizon_days = 30;

  const auto prop = propose(nullptr, full, base_pol);
  ASSERT_TRUE(prop.has_value());
  ASSERT_EQ(prop->data.status, "NO_FEASIBLE_CANDIDATE");

  const auto err_loop = write_proposal(tmp.path(), prop->data, nullptr);
  ASSERT_FALSE(err_loop.has_value());
  EXPECT_THAT(err_loop.error().message, HasSubstr("stat proposed_policy.json"));
  EXPECT_FALSE(std::filesystem::exists(tmp.path() / "proposal.json"));

  std::filesystem::remove(pol_link);
  OPTData placeholder;
  placeholder.schema = std::string(kSchemaOptV3);
  placeholder.category = Category{.name = "x", .size_bytes = 1};
  placeholder.tiers = {"STANDARD", "COLD"};
  placeholder.initial_tier = "STANDARD";
  placeholder.windows = OPTWindows{.train_start = 0, .split = 1, .end = 2};
  ASSERT_TRUE(write_artifact(pol_link, placeholder).has_value());
  const auto err_stale = write_proposal(tmp.path(), prop->data, nullptr);
  ASSERT_FALSE(err_stale.has_value());
  EXPECT_THAT(err_stale.error().message, HasSubstr("stale proposed_policy.json"));
  EXPECT_FALSE(std::filesystem::exists(tmp.path() / "proposal.json"));
}

TEST(Report, ProposeBreaksTrainCostTiesByAlphaAndTheta) {
  const Policy base_pol = default_test_policy();
  const auto make_cand = [](double alpha, std::vector<double> theta, double train_cost,
                            bool is_baseline) {
    const std::string id = format_candidate_id(alpha, theta, 0);
    CandidateB c = make_cand_b(id, alpha, std::move(theta));
    c.is_baseline = is_baseline;
    c.feasible = true;
    c.train = make_wm(train_cost, {0.01, 0.01});
    c.test = make_wm(train_cost + 10.0, {0.01, 0.01});
    c.layer_a = make_layer_a(train_cost, {0.01, 0.01}, {0.6, 0.3, 0.1}, train_cost + 10.0,
                             {0.01, 0.01}, {0.6, 0.3, 0.1});
    return c;
  };

  const CandidateB c1 = make_cand(0.2, {0.3, 0.1}, 50.0, false);
  const CandidateB c2 = make_cand(0.2, {0.3, 0.05}, 50.0, false);
  const CandidateB c3 = make_cand(0.4, {0.1, 0.01}, 50.0, false);
  const CandidateB base_cand = make_cand(
      base_pol.ewma_alpha, {base_pol.tiers[0].min_score, base_pol.tiers[1].min_score}, 60.0, true);
  FullData full = make_full({"STANDARD", "COLD", "GLACIER"}, {c1, c2, c3, base_cand});
  full.windows = OPTWindows{.train_start = 0, .split = 50, .end = 100};
  ASSERT_TRUE(validate_artifact(full).has_value());

  const auto res = propose(nullptr, full, base_pol);
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->data.status, "FEASIBLE");
  EXPECT_EQ(res->data.chosen_id, std::optional<std::string>(c2.id));
  EXPECT_EQ(res->data.train_ties_with_chosen, std::optional<std::int64_t>(2));
}

TEST(Report, GeneratesTraceSummaryAndChecksInvariants) {
  const Windows windows{.start = 0, .train_start = 1, .split = 2, .end = 4};
  const auto make_obj = [](std::string id, std::string cls, std::vector<DayCount> acc) {
    Object o;
    o.id = std::move(id);
    o.label_class = std::move(cls);
    o.end_day = 4;
    o.size = 4096;
    o.accesses = std::move(acc);
    return o;
  };
  Dataset ds;
  ds.objects = {
      make_obj("obj0", "decay", {{0, 2}, {1, 1}}),
      make_obj("obj1", "decay", {{0, 1}}),
      make_obj("obj2", "decay", {{0, 3}, {1, 2}, {2, 1}}),
      make_obj("obj3", "steady", {{0, 1}, {1, 1}, {2, 1}, {3, 1}}),
      make_obj("obj4", "steady", {{0, 2}, {3, 3}}),
  };
  ds.config = DatasetConfig{.start_day = 0, .n_days = 4};

  const auto ts = generate_trace_summary(ds, windows);
  ASSERT_TRUE(ts.has_value()) << ts.error().message;
  EXPECT_EQ(ts->n_objects, 5);
  EXPECT_EQ(ts->n_days, 4);
  EXPECT_EQ(ts->total_accesses, 19);
  EXPECT_EQ(ts->accesses_by_window.warmup, 9);
  EXPECT_EQ(ts->accesses_by_window.train, 4);
  EXPECT_EQ(ts->accesses_by_window.test, 6);
  EXPECT_EQ(ts->class_counts.at("decay"), 3);
  EXPECT_EQ(ts->class_counts.at("steady"), 2);
  EXPECT_EQ(ts->accesses_by_class.at("decay"), 10);
  EXPECT_EQ(ts->accesses_by_class.at("steady"), 9);
  EXPECT_EQ(ts->put_only_objects, 1);
  EXPECT_EQ(ts->max_daily_count, 3U);
  EXPECT_TRUE(validate_artifact(*ts).has_value());

  TraceSummaryData bad = *ts;
  bad.class_counts = {{"decay", 4}, {"steady", 2}};
  EXPECT_FALSE(validate_artifact(bad).has_value());
}

TEST(Report, GeneratesPaybackDataWithNullForNonPositiveSaving) {
  const auto cm =
      load_cost_model(std::string(TIERING_ALGO_EXAMPLE_DIR) + "/cost.aws-us-east-1.json");
  ASSERT_TRUE(cm.has_value()) << cm.error().message;

  const std::vector<std::string> tiers = {"STANDARD", "COLD", "GLACIER"};
  const std::vector<SizeCategory> cats = {
      SizeCategory{.name = "4KiB", .size_bytes = 4096},
      SizeCategory{.name = "1GiB", .size_bytes = 1073741824},
  };
  const auto pb = generate_payback_data(*cm, tiers, cats);
  EXPECT_EQ(pb.schema, kSchemaPaybackV2);
  ASSERT_EQ(pb.rows.size(), 6U);
  EXPECT_EQ(pb.rows[0].category, "4KiB");
  EXPECT_EQ(pb.rows[0].from, "STANDARD");
  EXPECT_EQ(pb.rows[0].to, "COLD");
  // For 4KiB objects, COLD min_billable_bytes = 128KiB makes COLD storage costlier than STANDARD.
  EXPECT_LT(pb.rows[0].saving_per_day, 0.0);
  EXPECT_FALSE(pb.rows[0].payback_days.has_value());
  EXPECT_EQ(pb.rows[3].category, "1GiB");
  EXPECT_GT(pb.rows[3].saving_per_day, 0.0);
  ASSERT_TRUE(pb.rows[3].payback_days.has_value());
  EXPECT_DOUBLE_EQ(pb.rows[3].payback_days.value_or(0.0),
                   pb.rows[3].move_cost / pb.rows[3].saving_per_day);
  EXPECT_TRUE(validate_artifact(pb).has_value());
}

}  // namespace
}  // namespace tiering::algo
