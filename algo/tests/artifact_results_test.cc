// SPDX-License-Identifier: LGPL-2.1-or-later
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstdint>
#include <functional>
#include <initializer_list>
#include <limits>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "artifact_test_helpers.h"
#include "tiering/algo/artifact.h"

namespace tiering::algo {
namespace {

using artifact_test::check_generated_field_mutations;
using artifact_test::check_golden_round_trip;
using artifact_test::read_fixture;
using ::testing::HasSubstr;

std::set<std::string, std::less<>> window_nullable(const std::string& prefix,
                                                   bool tier_fraction_nullable) {
  std::set<std::string, std::less<>> out = {
      prefix + ".transitions",
      prefix + ".ratio_to_opt",
  };
  if (tier_fraction_nullable) {
    out.insert(prefix + ".tier_fraction");
  }
  return out;
}

std::set<std::string, std::less<>> union_sets(
    std::initializer_list<std::set<std::string, std::less<>>> sets) {
  std::set<std::string, std::less<>> out;
  for (const auto& s : sets) {
    out.insert(s.begin(), s.end());
  }
  return out;
}

TEST(Artifact, SweepAndFullRoundTripGoGoldenFilesByteForByte) {
  for (const std::string_view name :
       {"artifact_sweep_full.json", "artifact_sweep_minimal.json", "artifact_sweep_extreme.json"}) {
    check_golden_round_trip<SweepData>(name, kSchemaSweepV3);
  }
  for (const std::string_view name :
       {"artifact_full_full.json", "artifact_full_minimal.json", "artifact_full_extreme.json"}) {
    check_golden_round_trip<FullData>(name, kSchemaFullV3);
  }
}

TEST(Artifact, SweepAndFullGeneratedFieldMutationsMatchSchema) {
  const auto sweep_nullable = union_sets({
      {"theta_grid.extra", "alphas[0].cd"},
      window_nullable("alphas[0].kept[0].train", false),
      window_nullable("alphas[0].kept[0].test", false),
      window_nullable("alphas[0].best_unconstrained.train", false),
      window_nullable("alphas[0].best_unconstrained.test", false),
      window_nullable("top_k[0].train", false),
      window_nullable("top_k[0].test", false),
  });
  const std::set<std::string, std::less<>> sweep_maps = {
      "alphas[0].kept[0].train.transitions",
      "alphas[0].kept[0].test.transitions",
      "alphas[0].best_unconstrained.train.transitions",
      "alphas[0].best_unconstrained.test.transitions",
      "top_k[0].train.transitions",
      "top_k[0].test.transitions",
  };
  check_generated_field_mutations<SweepData>("artifact_sweep_full.json", kSchemaSweepV3,
                                             sweep_nullable, sweep_maps);

  const auto full_nullable = union_sets({
      {"candidates[0].final_tier_fraction"},
      window_nullable("candidates[0].train", true),
      window_nullable("candidates[0].test", true),
      window_nullable("candidates[0].layer_a.train", false),
      window_nullable("candidates[0].layer_a.test", false),
      window_nullable("candidates[0].by_class[Z_last].train", true),
      window_nullable("candidates[0].by_class[Z_last].test", true),
      window_nullable("candidates[0].by_class[a<b&c>d].train", true),
      window_nullable("candidates[0].by_class[a<b&c>d].test", true),
  });
  const std::set<std::string, std::less<>> full_maps = {
      "candidates[0].jobs_by_path",
      "candidates[0].by_class",
      "candidates[0].train.transitions",
      "candidates[0].test.transitions",
      "candidates[0].layer_a.train.transitions",
      "candidates[0].layer_a.test.transitions",
      "candidates[0].by_class.Z_last.train.transitions",
      "candidates[0].by_class.Z_last.test.transitions",
      "candidates[0].by_class.a<b&c>d.train.transitions",
      "candidates[0].by_class.a<b&c>d.test.transitions",
  };
  check_generated_field_mutations<FullData>("artifact_full_full.json", kSchemaFullV3, full_nullable,
                                            full_maps);
}

TEST(Artifact, ValidatesSweepConstraints) {
  auto base = parse_artifact<SweepData>(read_fixture("artifact_sweep_full.json"), kSchemaSweepV3);
  ASSERT_TRUE(base.has_value());

  {
    SweepData bad = *base;
    bad.schema = "rgw-tiering-algo/sweep/v2";
    const auto res = parse_artifact<SweepData>(*encode_artifact(bad), kSchemaSweepV3);
    ASSERT_FALSE(res.has_value());
    EXPECT_THAT(res.error().message, HasSubstr("schema mismatch"));
  }
  {
    SweepData bad = *base;
    bad.top_k[0].theta = {0.5, 0.5};
    bad.top_k[0].id = format_candidate_id(bad.top_k[0].alpha, bad.top_k[0].theta, 0);
    EXPECT_THAT(validate_artifact(bad).error().message, HasSubstr("top_k[0].theta"));
  }
  {
    SweepData bad = *base;
    bad.top_k[0].theta = {1.0, 0.0};
    bad.top_k[0].id = format_candidate_id(bad.top_k[0].alpha, bad.top_k[0].theta, 0);
    EXPECT_THAT(validate_artifact(bad).error().message, HasSubstr("top_k[0].theta[1]"));
  }
  {
    SweepData bad = *base;
    bad.top_k[0].theta = {std::numeric_limits<double>::infinity(), 0.1};
    bad.top_k[0].id = format_candidate_id(bad.top_k[0].alpha, bad.top_k[0].theta, 0);
    EXPECT_THAT(validate_artifact(bad).error().message, HasSubstr("finite"));
  }
  {
    SweepData bad = *base;
    bad.top_k[0].theta = {1.0};
    bad.top_k[0].id = format_candidate_id(bad.top_k[0].alpha, bad.top_k[0].theta, 0);
    EXPECT_THAT(validate_artifact(bad).error().message, HasSubstr("theta length"));
  }
  {
    SweepData bad = *base;
    bad.top_k[0].id = "wrong_id_format";
    EXPECT_THAT(validate_artifact(bad).error().message, HasSubstr("top_k[0].id"));
  }
  {
    SweepData bad = *base;
    bad.top_k[0].min_object_size_bytes = 4096;
    bad.top_k[0].id = format_candidate_id(bad.top_k[0].alpha, bad.top_k[0].theta, 4096);
    EXPECT_THAT(validate_artifact(bad).error().message,
                HasSubstr("min_object_size_bytes: must be 0 for layer A"));
  }
  {
    SweepData bad = *base;
    bad.alphas[0].kept[0].train.cold_access_ratio = {0.1};
    EXPECT_THAT(validate_artifact(bad).error().message,
                HasSubstr("alphas[0].kept[0].train.cold_access_ratio"));
  }
  {
    SweepData bad = *base;
    bad.alphas[0].best_unconstrained.test.tier_fraction.reset();
    EXPECT_THAT(validate_artifact(bad).error().message,
                HasSubstr("alphas[0].best_unconstrained.test.tier_fraction"));
  }
}

TEST(Artifact, ValidatesFullConstraints) {
  auto base = parse_artifact<FullData>(read_fixture("artifact_full_full.json"), kSchemaFullV3);
  ASSERT_TRUE(base.has_value());

  {
    FullData bad = *base;
    bad.schema = "rgw-tiering-algo/full/v2";
    const auto res = parse_artifact<FullData>(*encode_artifact(bad), kSchemaFullV3);
    ASSERT_FALSE(res.has_value());
    EXPECT_THAT(res.error().message, HasSubstr("schema mismatch"));
  }
  {
    FullData bad = *base;
    bad.windows = OPTWindows{.train_start = 5, .split = 5, .end = 10};
    EXPECT_THAT(validate_artifact(bad).error().message, HasSubstr("windows"));
  }
  {
    FullData bad = *base;
    bad.candidates[1].by_class["decay"].train.cold_access_ratio = {};
    EXPECT_THAT(validate_artifact(bad).error().message,
                HasSubstr("by_class[decay].train.cold_access_ratio"));
  }
  {
    FullData bad = *base;
    bad.candidates[1].by_class["decay"].train.cold_access_ratio = {0.1, 0.2};
    bad.candidates[1].by_class["decay"].train.tier_fraction = std::vector<double>{1.0};
    bad.candidates[1].by_class["decay"].test.cold_access_ratio = {0.1, 0.2};
    EXPECT_THAT(validate_artifact(bad).error().message,
                HasSubstr("by_class[decay].train.tier_fraction: must be null for layer B"));
  }
  {
    FullData bad = *base;
    bad.candidates[0].layer_a.train.tier_fraction.reset();
    EXPECT_THAT(validate_artifact(bad).error().message, HasSubstr("layer_a.train.tier_fraction"));
  }
  {
    FullData bad = *base;
    bad.candidates[0].id = "bad";
    EXPECT_THAT(validate_artifact(bad).error().message, HasSubstr("candidates[0](bad).id"));
  }
}

TEST(Artifact, ProposalPaybackAndTraceSummaryRoundTripGoGoldenFilesByteForByte) {
  const std::string_view proposal_files[] = {
      "artifact_proposal_feasible.json",
      "artifact_proposal_infeasible.json",
      "artifact_proposal_extreme.json",
  };
  for (const std::string_view name : proposal_files) {
    check_golden_round_trip<ProposalData>(name, kSchemaProposalV2);
  }
  const std::string_view payback_files[] = {
      "artifact_payback_full.json",
      "artifact_payback_minimal.json",
      "artifact_payback_extreme.json",
  };
  for (const std::string_view name : payback_files) {
    check_golden_round_trip<PaybackData>(name, kSchemaPaybackV2);
  }
  const std::string_view summary_files[] = {
      "artifact_trace_summary_full.json",
      "artifact_trace_summary_minimal.json",
      "artifact_trace_summary_extreme.json",
  };
  for (const std::string_view name : summary_files) {
    check_golden_round_trip<TraceSummaryData>(name, kSchemaTraceSummaryV2);
  }
}

TEST(Artifact, ProposalPaybackAndTraceSummaryGeneratedFieldMutationsMatchSchema) {
  // Infeasible proposal exercises nullable fields while stability remains required and non-null.
  const auto prop_nullable = union_sets({
      {"chosen_id", "chosen", "stability.spearman", "chosen_gap", "train_ties_with_chosen"},
      window_nullable("top_violators[0].train", true),
  });
  const std::set<std::string, std::less<>> prop_maps = {
      "top_violators[0].train.transitions",
  };
  check_generated_field_mutations<ProposalData>("artifact_proposal_infeasible.json",
                                                kSchemaProposalV2, prop_nullable, prop_maps);

  check_generated_field_mutations<PaybackData>("artifact_payback_full.json", kSchemaPaybackV2,
                                               {"rows[0].payback_days"});

  const std::set<std::string, std::less<>> summary_maps = {
      "class_counts",
      "accesses_by_class",
  };
  check_generated_field_mutations<TraceSummaryData>("artifact_trace_summary_full.json",
                                                    kSchemaTraceSummaryV2, {}, summary_maps);
}

TEST(Artifact, ValidatesProposalPaybackAndTraceSummaryConstraints) {
  // Proposal checks
  {
    auto base = parse_artifact<ProposalData>(read_fixture("artifact_proposal_feasible.json"),
                                             kSchemaProposalV2);
    ASSERT_TRUE(base.has_value());
    {
      ProposalData bad = *base;
      bad.schema = "rgw-tiering-algo/proposal/v1";
      EXPECT_THAT(validate_artifact(bad).error().message, HasSubstr("schema mismatch"));
    }
    {
      ProposalData bad = *base;
      bad.category.name.clear();
      EXPECT_THAT(validate_artifact(bad).error().message, HasSubstr("category.name"));
    }
    {
      ProposalData bad = *base;
      bad.status = "UNKNOWN";
      EXPECT_THAT(validate_artifact(bad).error().message, HasSubstr("status"));
    }
    {
      ProposalData bad = *base;
      bad.chosen_id.reset();
      EXPECT_THAT(validate_artifact(bad).error().message, HasSubstr("chosen_id"));
    }
    {
      ProposalData bad = *base;
      ASSERT_TRUE(bad.chosen.has_value());
      CandidateB chosen = bad.chosen.value_or(CandidateB{});
      chosen.id = "wrong";
      bad.chosen = chosen;
      EXPECT_THAT(validate_artifact(bad).error().message, HasSubstr("chosen.id"));
    }
    {
      ProposalData bad = *base;
      ASSERT_TRUE(bad.chosen.has_value());
      CandidateB chosen = bad.chosen.value_or(CandidateB{});
      chosen.layer_a.train.tier_fraction.reset();
      bad.chosen = chosen;
      EXPECT_THAT(validate_artifact(bad).error().message,
                  HasSubstr("chosen.layer_a.train.tier_fraction"));
    }
    {
      ProposalData bad = *base;
      bad.status = "NO_FEASIBLE_CANDIDATE";
      EXPECT_THAT(validate_artifact(bad).error().message, HasSubstr("must be null"));
    }
  }

  // Payback checks
  {
    auto base =
        parse_artifact<PaybackData>(read_fixture("artifact_payback_full.json"), kSchemaPaybackV2);
    ASSERT_TRUE(base.has_value());
    {
      PaybackData bad = *base;
      bad.schema = "rgw-tiering-algo/payback/v1";
      EXPECT_THAT(validate_artifact(bad).error().message, HasSubstr("schema mismatch"));
    }
    {
      PaybackData bad = *base;
      bad.rows[0].category.clear();
      EXPECT_THAT(validate_artifact(bad).error().message, HasSubstr("rows[0].category"));
    }
    {
      PaybackData bad = *base;
      bad.rows[0].size_bytes = 0;
      EXPECT_THAT(validate_artifact(bad).error().message, HasSubstr("rows[0].size_bytes"));
    }
    {
      PaybackData bad = *base;
      bad.rows[0].to = bad.rows[0].from;
      EXPECT_THAT(validate_artifact(bad).error().message, HasSubstr("rows[0]"));
    }
  }

  // TraceSummary checks including overflow and order-independent sums
  {
    auto base = parse_artifact<TraceSummaryData>(read_fixture("artifact_trace_summary_full.json"),
                                                 kSchemaTraceSummaryV2);
    ASSERT_TRUE(base.has_value());
    {
      TraceSummaryData bad = *base;
      bad.schema = "rgw-tiering-algo/trace_summary/v1";
      EXPECT_THAT(validate_artifact(bad).error().message, HasSubstr("schema mismatch"));
    }
    {
      TraceSummaryData bad = *base;
      bad.n_objects = 0;
      EXPECT_THAT(validate_artifact(bad).error().message, HasSubstr("n_objects"));
    }
    {
      TraceSummaryData bad = *base;
      bad.n_days = 0;
      EXPECT_THAT(validate_artifact(bad).error().message, HasSubstr("n_days"));
    }
    {
      TraceSummaryData bad = *base;
      bad.windows = OPTWindows{.train_start = 10, .split = 10, .end = 20};
      EXPECT_THAT(validate_artifact(bad).error().message, HasSubstr("windows"));
    }
    {
      TraceSummaryData bad = *base;
      bad.class_counts["decay"] = 8;
      EXPECT_THAT(validate_artifact(bad).error().message, HasSubstr("sum(class_counts)"));
    }
    {
      TraceSummaryData bad = *base;
      bad.accesses_by_class["decay"] = 81;
      EXPECT_THAT(validate_artifact(bad).error().message, HasSubstr("sum(accesses_by_class)"));
    }
    {
      TraceSummaryData bad = *base;
      bad.accesses_by_window.test = 31;
      EXPECT_THAT(validate_artifact(bad).error().message, HasSubstr("warmup+train+test"));
    }
    // Overflow must be caught rather than wrapping silently.
    {
      const auto max_i64 = std::numeric_limits<std::int64_t>::max();
      TraceSummaryData bad = *base;
      bad.n_objects = 1;
      bad.class_counts = {{"a", max_i64}, {"b", max_i64}, {"c", 3}};
      const auto res = validate_artifact(bad);
      ASSERT_FALSE(res.has_value());
      EXPECT_THAT(res.error().message, HasSubstr("overflows"));
    }
    // Intermediate cancellation must succeed regardless of key ordering.
    {
      const auto max_i64 = std::numeric_limits<std::int64_t>::max();
      TraceSummaryData ok = *base;
      ok.n_objects = max_i64;
      ok.class_counts = {{"a", max_i64}, {"b", max_i64}, {"c", -max_i64}};
      EXPECT_TRUE(validate_artifact(ok).has_value());
    }
  }
}

}  // namespace
}  // namespace tiering::algo
