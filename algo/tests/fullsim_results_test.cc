// SPDX-License-Identifier: LGPL-2.1-or-later
#include <gtest/gtest.h>

#include <cstddef>
#include <vector>

#include "temp_dir.h"
#include "test_oracle.h"
#include "tiering/algo/aggregate.h"
#include "tiering/algo/artifact.h"
#include "tiering/algo/config.h"
#include "tiering/algo/cost.h"
#include "tiering/algo/fullsim.h"
#include "tiering/algo/report.h"
#include "tiering/algo/trace.h"
#include "tiering/policy.h"

namespace tiering::algo {
namespace {
CandidateA winner(double alpha, double threshold) {
  CandidateA c;
  c.alpha = alpha;
  c.theta = {threshold};
  c.id = format_candidate_id(alpha, c.theta, 0);
  return c;
}

TEST(FullResults, ComparesBothWindowsWithIndependentOracleAndGoFile) {
  auto model = load_cost_model(TIERING_ALGO_EXAMPLE_DIR "/cost.aws-us-east-1.json").value();
  Policy policy{.4, {{"STANDARD", {}, .5}, {"COLD", {}, 0}}, 8192, 1, 10};
  Dataset data;
  data.config = {0, 10};
  data.objects = {{"obj_small", 0, "decay", 0, 10, 4096, {{1, 5}, {6, 5}}},
                  {"obj_large", 1, "steady", 0, 10, 65536, {{1, 10}, {6, 10}}}};
  Experiment exp;
  exp.objective.minimize = "total_cost";
  exp.workers = 1;
  SizeCategory category{"64KiB", 65536};
  OPTData opt;
  opt.train.total = 200;
  opt.test.total = 100;
  SweepData sweep;
  sweep.top_k = {winner(.4, .5)};
  TempDir dir("full");
  auto path = dir.path() / "full.json";
  auto result =
      execute_simulate(exp, data, model, policy, {0, 0, 5, 10}, sweep, opt, {}, category, path);
  ASSERT_TRUE(result) << result.error().message;
  auto full = read_artifact<FullData>(path, kSchemaFullV3);
  ASSERT_TRUE(full) << full.error().message;
  EXPECT_EQ(*full, *result);
  EXPECT_EQ(file_sha256(path).value(),
            "6b08a430a0b053be8505ed4b292e44505ed0894ea5f3c208d4429a15cfd8120a");
  ASSERT_EQ(full->candidates.size(), 2U);
  EXPECT_TRUE(full->candidates.front().is_baseline);
  EXPECT_EQ(full->candidates.front().min_object_size_bytes, 8192);
  EXPECT_EQ(full->candidates.back().min_object_size_bytes, 0);
  for (const auto& c : full->candidates) {
    auto train = simulate_window_oracle(data, model, full->tiers, 0, c.alpha, c.theta,
                                        c.min_object_size_bytes, 0, 5)
                     .value();
    auto test = simulate_window_oracle(data, model, full->tiers, 0, c.alpha, c.theta,
                                       c.min_object_size_bytes, 5, 10)
                    .value();
    EXPECT_NEAR(c.layer_a.train.total, train.total, 1e-9);
    EXPECT_NEAR(c.layer_a.test.total, test.total, 1e-9);
    EXPECT_NEAR(c.delta_total_train, train.total - c.train.total, 1e-9);
    EXPECT_NEAR(c.delta_total_test, test.total - c.test.total, 1e-9);
    EXPECT_EQ(c.layer_a.train.ratio_to_opt, c.layer_a.train.total / 200);
    EXPECT_EQ(c.layer_a.test.ratio_to_opt, c.layer_a.test.total / 100);
    EXPECT_EQ(c.train.ratio_to_opt, c.train.total / 200);
    EXPECT_EQ(c.test.ratio_to_opt, c.test.total / 100);
  }
  data.objects.front().label_class.clear();
  exp.warmup_days = 1;
  exp.objective.constraints = {{"mean_latency_ms", "", 1}};
  auto constrained = execute_simulate(exp, data, model, policy, {0, 1, 5, 10}, sweep, opt,
                                      {{"obj_small", "fallback"}}, category);
  ASSERT_TRUE(constrained) << constrained.error().message;
  for (const auto& candidate : constrained->candidates) {
    EXPECT_TRUE(candidate.by_class.contains("fallback"));
    EXPECT_FALSE(candidate.feasible);
    EXPECT_FALSE(candidate.feasible_test);
    EXPECT_GT(candidate.violation, 0);
  }
  EXPECT_EQ(bytes_sha256(encode_artifact(*constrained).value()).value(),
            "328a310f5f7a73d6500e9c3911cad9b66296a05b03662953ae128b549b14c5fa");
  exp.warmup_days = 0;
  auto no_opt =
      execute_simulate(exp, data, model, policy, {0, 0, 5, 10}, sweep, {}, {}, category).value();
  for (const auto& c : no_opt.candidates) {
    EXPECT_FALSE(c.train.ratio_to_opt);
    EXPECT_FALSE(c.layer_a.test.ratio_to_opt);
  }
  EXPECT_FALSE(execute_simulate(exp, data, model, policy, {0, 0, 5, 10}, sweep, opt, {}, category,
                                dir.path()));
}

TEST(FullResults, KeepsOneBaselineAndLeavesPolicyUnchangedThroughProposal) {
  auto original = [] {
    return Policy{.3, {{"STANDARD", {"HOT"}, .5}, {"COLD", {}, 0}}, 4096, 2, 60};
  };
  auto policy = original();
  Candidate candidate{"", .7, {.9}, 0, 5, 120, false};
  auto built = build_policy(policy, candidate).value();
  EXPECT_EQ(built.ewma_alpha, .7);
  EXPECT_EQ(built.tiers.front().min_score, .9);
  EXPECT_EQ(policy, original());
  FullData full;
  full.schema = kSchemaFullV2;
  full.tiers = {"STANDARD", "COLD", "GLACIER"};
  full.initial_tier = "STANDARD";
  auto& c = full.candidates.emplace_back();
  c.alpha = candidate.alpha;
  c.theta = candidate.theta;
  c.feasible = true;
  c.train.total = 100;
  auto proposal = propose(nullptr, full, policy);
  ASSERT_TRUE(proposal) << proposal.error().message;
  EXPECT_EQ(policy, original());
  const std::vector<CandidateA> winners{winner(.3, .5), winner(.5, .6), winner(.8, .2)};
  auto list = build_candidate_list(policy, winners);
  ASSERT_EQ(list.size(), 4U);
  for (std::size_t i = 0; i < list.size(); ++i) {
    EXPECT_EQ(list[i].is_baseline, i == 0);
    EXPECT_EQ(list[i].min_object_size_bytes, i == 0 ? 4096 : 0);
  }
  EXPECT_EQ(policy, original());
}
}  // namespace
}  // namespace tiering::algo
