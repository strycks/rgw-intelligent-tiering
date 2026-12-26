// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/algo/config.h"

#include <gtest/gtest.h>

#include <bit>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <nlohmann/json.hpp>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>

#include "temp_dir.h"
#include "tiering/algo/trace.h"
#include "tiering/policy.h"

namespace tiering::algo {
namespace {

constexpr std::string_view kValidExperimentJson = R"({
  "schema": "rgw-tiering-algo/experiment/v3",
  "generator_config": "synthetic.json",
  "cost": "cost.json",
  "base_policy": "policy.json",
  "size_categories": [
    {"name": "4KiB", "size_bytes": 4096},
    {"name": "1GiB", "size_bytes": 1073741824}
  ],
  "warmup_days": 1,
  "train_fraction": 0.6,
  "objective": {
    "minimize": "total_cost",
    "constraints": [
      {"metric": "cold_access_ratio", "tier_from": "COLD", "max": 0.05}
    ]
  },
  "alpha_grid": [0.1, 0.5],
  "refine_top": 1,
  "refine_points": 3,
  "refine_rounds": 1,
  "theta_grid": {
    "min": 0.0001,
    "max": 100.0,
    "rel_step": 0.05,
    "max_points": 1024,
    "extra": [1.0]
  },
  "k_per_alpha": 2,
  "top_k": 5,
  "cd": {
    "restarts": 1,
    "max_rounds": 2,
    "seed": 123
  },
  "workers": 2,
  "max_objects": 100,
  "max_records": 1000
})";

template <typename Fn>
std::string mutate_json(std::string_view base, Fn&& fn) {
  auto doc = nlohmann::json::parse(base);
  fn(doc);
  return doc.dump();
}

void expect_parse_error_contains(std::string_view json_text, std::string_view substr) {
  const auto res = parse_experiment(json_text, "/tmp/test/experiment.json");
  ASSERT_FALSE(res.has_value()) << "expected error containing \"" << substr << "\"";
  EXPECT_NE(res.error().message.find(substr), std::string::npos)
      << "error \"" << res.error().message << "\" does not contain \"" << substr << "\"";
}

TEST(Config, DistinguishesMissingAndEmptyGridExtras) {
  auto doc = nlohmann::json::parse(kValidExperimentJson);
  doc["theta_grid"].erase("extra");
  auto missing = parse_experiment(doc.dump(), "experiment.json");
  ASSERT_TRUE(missing);
  EXPECT_FALSE(missing->theta_grid.explicit_empty_extra);
  doc["theta_grid"]["extra"] = nlohmann::json::array();
  auto empty = parse_experiment(doc.dump(), "experiment.json");
  ASSERT_TRUE(empty);
  EXPECT_TRUE(empty->theta_grid.explicit_empty_extra);
}

TEST(Config, RejectsMissingRequiredFieldsAndNullsAndUnknownKeys) {
  const std::string root_required[] = {
      "schema",      "cost",
      "base_policy", "size_categories",
      "warmup_days", "objective",
      "alpha_grid",  "refine_rounds",
      "refine_top",  "refine_points",
      "theta_grid",  "k_per_alpha",
      "top_k",       "cd",
      "workers",     "max_objects",
      "max_records",
  };
  for (const auto& field : root_required) {
    SCOPED_TRACE("missing root " + field);
    expect_parse_error_contains(
        mutate_json(kValidExperimentJson, [&](nlohmann::json& j) { j.erase(field); }), field);
  }

  for (const auto& field : {"name", "size_bytes"}) {
    SCOPED_TRACE(std::string("missing size_categories[0].") + field);
    expect_parse_error_contains(
        mutate_json(kValidExperimentJson,
                    [&](nlohmann::json& j) { j["size_categories"][0].erase(field); }),
        std::string("size_categories[0].") + field);
  }
  for (const auto& field : {"minimize", "constraints"}) {
    SCOPED_TRACE(std::string("missing objective.") + field);
    expect_parse_error_contains(
        mutate_json(kValidExperimentJson, [&](nlohmann::json& j) { j["objective"].erase(field); }),
        std::string("objective.") + field);
  }
  for (const auto& field : {"metric", "max"}) {
    SCOPED_TRACE(std::string("missing objective.constraints[0].") + field);
    expect_parse_error_contains(
        mutate_json(kValidExperimentJson,
                    [&](nlohmann::json& j) { j["objective"]["constraints"][0].erase(field); }),
        std::string("objective.constraints[0].") + field);
  }
  for (const auto& field : {"min", "max", "rel_step", "max_points"}) {
    SCOPED_TRACE(std::string("missing theta_grid.") + field);
    expect_parse_error_contains(
        mutate_json(kValidExperimentJson, [&](nlohmann::json& j) { j["theta_grid"].erase(field); }),
        std::string("theta_grid.") + field);
  }
  for (const auto& field : {"restarts", "max_rounds", "seed"}) {
    SCOPED_TRACE(std::string("missing cd.") + field);
    expect_parse_error_contains(
        mutate_json(kValidExperimentJson, [&](nlohmann::json& j) { j["cd"].erase(field); }),
        std::string("cd.") + field);
  }

  // Null at various levels (assert full nested paths)
  expect_parse_error_contains(
      mutate_json(kValidExperimentJson, [](nlohmann::json& j) { j["cost"] = nullptr; }),
      "\"cost\"");
  expect_parse_error_contains(
      mutate_json(kValidExperimentJson, [](nlohmann::json& j) { j["cd"]["seed"] = nullptr; }),
      "\"cd.seed\"");
  expect_parse_error_contains(
      mutate_json(kValidExperimentJson,
                  [](nlohmann::json& j) { j["size_categories"][0]["name"] = nullptr; }),
      "\"size_categories[0].name\"");

  // Unknown and removed obsolete keys
  expect_parse_error_contains(
      mutate_json(kValidExperimentJson, [](nlohmann::json& j) { j["extra_bad_key"] = "bad"; }),
      "extra_bad_key");
  expect_parse_error_contains(
      mutate_json(kValidExperimentJson, [](nlohmann::json& j) { j["cd"]["bad_cd_key"] = 123; }),
      "cd.bad_cd_key");
  expect_parse_error_contains(
      mutate_json(kValidExperimentJson,
                  [](nlohmann::json& j) { j["theta_grid"]["bad_theta_key"] = 123; }),
      "theta_grid.bad_theta_key");
  expect_parse_error_contains(
      mutate_json(kValidExperimentJson, [](nlohmann::json& j) { j["day_seconds"] = 86400; }),
      "day_seconds");
  expect_parse_error_contains(
      mutate_json(
          kValidExperimentJson,
          [](nlohmann::json& j) { j["min_object_size_candidates"] = nlohmann::json::array({0}); }),
      "min_object_size_candidates");
  expect_parse_error_contains(
      mutate_json(kValidExperimentJson, [](nlohmann::json& j) { j["max_object_days"] = 100000; }),
      "max_object_days");

  // Trailing data
  expect_parse_error_contains(std::string(kValidExperimentJson) + " {}", "invalid JSON");

  // Wrong-case and duplicate keys
  expect_parse_error_contains(
      mutate_json(kValidExperimentJson, [](nlohmann::json& j) { j["Cost"] = "x"; }), "Cost");
  const std::string dup_json = "{\"schema\":\"rgw-tiering-algo/experiment/v3\"," +
                               std::string(kValidExperimentJson.substr(1));
  expect_parse_error_contains(dup_json, "duplicate");

  // Valid trace + split_day alternative
  const auto trace_split = parse_experiment(mutate_json(kValidExperimentJson,
                                                        [](nlohmann::json& j) {
                                                          j.erase("generator_config");
                                                          j["trace"] = "trace.csv.gz";
                                                          j.erase("train_fraction");
                                                          j["split_day"] = 10;
                                                        }),
                                            "/tmp/test/experiment.json");
  ASSERT_TRUE(trace_split.has_value()) << trace_split.error().message;
  EXPECT_EQ(trace_split->resolved_trace, "/tmp/test/trace.csv.gz");
  EXPECT_EQ(trace_split->split_day, 10);

  // Mutual exclusivity and required pairs
  expect_parse_error_contains(
      mutate_json(kValidExperimentJson, [](nlohmann::json& j) { j.erase("generator_config"); }),
      "trace");
  expect_parse_error_contains(
      mutate_json(kValidExperimentJson, [](nlohmann::json& j) { j["trace"] = "t.csv"; }), "trace");
  expect_parse_error_contains(
      mutate_json(kValidExperimentJson, [](nlohmann::json& j) { j.erase("train_fraction"); }),
      "train_fraction");
  expect_parse_error_contains(
      mutate_json(kValidExperimentJson, [](nlohmann::json& j) { j["split_day"] = 10; }),
      "split_day");
}

TEST(Config, ValidatesConstraintsCategoriesAndLimits) {
  // Constraint tier_from rules
  expect_parse_error_contains(
      mutate_json(kValidExperimentJson,
                  [](nlohmann::json& j) { j["objective"]["constraints"][0].erase("tier_from"); }),
      "objective.constraints[0].tier_from");
  expect_parse_error_contains(
      mutate_json(kValidExperimentJson,
                  [](nlohmann::json& j) {
                    j["objective"]["constraints"] = nlohmann::json::array(
                        {{{"metric", "mean_latency_ms"}, {"max", 50}, {"tier_from", ""}}});
                  }),
      "objective.constraints[0].tier_from");
  expect_parse_error_contains(
      mutate_json(kValidExperimentJson,
                  [](nlohmann::json& j) {
                    j["objective"]["constraints"] = nlohmann::json::array(
                        {{{"metric", "mean_latency_ms"}, {"max", 50}, {"tier_from", "COLD"}}});
                  }),
      "objective.constraints[0].tier_from");

  // Category validation
  expect_parse_error_contains(mutate_json(kValidExperimentJson,
                                          [](nlohmann::json& j) {
                                            j["size_categories"] = nlohmann::json::array(
                                                {{{"name", "4KiB"}, {"size_bytes", 4096}},
                                                 {{"name", "4KiB"}, {"size_bytes", 8192}}});
                                          }),
                              "duplicated");
  expect_parse_error_contains(mutate_json(kValidExperimentJson,
                                          [](nlohmann::json& j) {
                                            j["size_categories"] = nlohmann::json::array(
                                                {{{"name", "4KiB_1"}, {"size_bytes", 4096}},
                                                 {{"name", "4KiB_2"}, {"size_bytes", 4096}}});
                                          }),
                              "duplicated");
  expect_parse_error_contains(
      mutate_json(kValidExperimentJson,
                  [](nlohmann::json& j) {
                    j["size_categories"] = nlohmann::json::array(
                        {{{"name", "Bad Name with Spaces!"}, {"size_bytes", 4096}}});
                  }),
      "size_categories[0].name");
  expect_parse_error_contains(
      mutate_json(kValidExperimentJson,
                  [](nlohmann::json& j) { j["size_categories"] = nlohmann::json::array(); }),
      "1..16");

  // 16 categories allowed; 17 rejected
  auto make_cats = [](int count) {
    nlohmann::json arr = nlohmann::json::array();
    for (int i = 0; i < count; ++i) {
      arr.push_back({{"name", "cat_" + std::to_string(i)}, {"size_bytes", 1000 + i}});
    }
    return arr;
  };
  EXPECT_TRUE(parse_experiment(
                  mutate_json(kValidExperimentJson,
                              [&](nlohmann::json& j) { j["size_categories"] = make_cats(16); }),
                  "/tmp/test/exp.json")
                  .has_value());
  expect_parse_error_contains(
      mutate_json(kValidExperimentJson,
                  [&](nlohmann::json& j) { j["size_categories"] = make_cats(17); }),
      "1..16");

  // size_bytes limits: 1 and 2^53 allowed; 0 and 2^53+1 rejected
  auto set_size = [&](std::int64_t bytes) {
    return mutate_json(kValidExperimentJson, [&](nlohmann::json& j) {
      j["size_categories"] = nlohmann::json::array({{{"name", "one"}, {"size_bytes", bytes}}});
    });
  };
  EXPECT_TRUE(parse_experiment(set_size(1), "/tmp/test/exp.json").has_value());
  EXPECT_TRUE(parse_experiment(set_size(kMaxSizeCategoryBytes), "/tmp/test/exp.json").has_value());
  expect_parse_error_contains(set_size(0), "size_bytes");
  expect_parse_error_contains(set_size(kMaxSizeCategoryBytes + 1), "size_bytes");

  // workers limits: 1 and 64 allowed; 0 and 65 rejected
  EXPECT_TRUE(parse_experiment(
                  mutate_json(kValidExperimentJson, [](nlohmann::json& j) { j["workers"] = 1; }),
                  "/tmp/test/exp.json")
                  .has_value());
  EXPECT_TRUE(parse_experiment(
                  mutate_json(kValidExperimentJson, [](nlohmann::json& j) { j["workers"] = 64; }),
                  "/tmp/test/exp.json")
                  .has_value());
  expect_parse_error_contains(
      mutate_json(kValidExperimentJson, [](nlohmann::json& j) { j["workers"] = 0; }), "workers");
  expect_parse_error_contains(
      mutate_json(kValidExperimentJson, [](nlohmann::json& j) { j["workers"] = 65; }), "workers");

  // Category count limit is checked before converting elements.
  expect_parse_error_contains(mutate_json(kValidExperimentJson,
                                          [&](nlohmann::json& j) {
                                            auto cats = make_cats(16);
                                            cats.push_back(42);
                                            j["size_categories"] = cats;
                                          }),
                              "1..16");

  // Other numeric limits just inside and just outside
  expect_parse_error_contains(
      mutate_json(kValidExperimentJson, [](nlohmann::json& j) { j["schema"] = "bad/v1"; }),
      "schema");
  expect_parse_error_contains(
      mutate_json(kValidExperimentJson, [](nlohmann::json& j) { j["cost"] = "   "; }), "cost");
  expect_parse_error_contains(
      mutate_json(kValidExperimentJson, [](nlohmann::json& j) { j["cost"] = "\u00a0"; }), "cost");
  expect_parse_error_contains(
      mutate_json(kValidExperimentJson, [](nlohmann::json& j) { j["base_policy"] = " "; }),
      "base_policy");
  expect_parse_error_contains(
      mutate_json(kValidExperimentJson, [](nlohmann::json& j) { j["base_policy"] = "\u3000"; }),
      "base_policy");
  expect_parse_error_contains(
      mutate_json(kValidExperimentJson,
                  [](nlohmann::json& j) { j["objective"]["minimize"] = "latency"; }),
      "objective.minimize");
  expect_parse_error_contains(
      mutate_json(kValidExperimentJson,
                  [](nlohmann::json& j) { j["objective"]["constraints"][0]["metric"] = "other"; }),
      "objective.constraints[0].metric");
  EXPECT_TRUE(parse_experiment(mutate_json(kValidExperimentJson,
                                           [](nlohmann::json& j) {
                                             j["objective"]["constraints"][0]["max"] = 0.0001;
                                           }),
                               "/tmp/test/exp.json")
                  .has_value());
  expect_parse_error_contains(
      mutate_json(kValidExperimentJson,
                  [](nlohmann::json& j) { j["objective"]["constraints"][0]["max"] = 0.0; }),
      "objective.constraints[0].max");
  expect_parse_error_contains(
      mutate_json(kValidExperimentJson,
                  [](nlohmann::json& j) { j["objective"]["constraints"][0]["max"] = -1.0; }),
      "objective.constraints[0].max");
  expect_parse_error_contains(
      mutate_json(kValidExperimentJson,
                  [](nlohmann::json& j) { j["objective"]["constraints"][0]["tier_from"] = "   "; }),
      "objective.constraints[0].tier_from");
  expect_parse_error_contains(
      mutate_json(
          kValidExperimentJson,
          [](nlohmann::json& j) { j["objective"]["constraints"][0]["tier_from"] = "\u00a0"; }),
      "objective.constraints[0].tier_from");

  // Category name length boundaries: 1 and 32 accepted; 0 and 33 rejected.
  auto set_cat_name = [&](const std::string& name) {
    return mutate_json(kValidExperimentJson, [&](nlohmann::json& j) {
      j["size_categories"] = nlohmann::json::array({{{"name", name}, {"size_bytes", 4096}}});
    });
  };
  EXPECT_TRUE(parse_experiment(set_cat_name("a"), "/tmp/test/exp.json").has_value());
  EXPECT_TRUE(
      parse_experiment(set_cat_name(std::string(32, 'a')), "/tmp/test/exp.json").has_value());
  expect_parse_error_contains(set_cat_name(""), "size_categories[0].name");
  expect_parse_error_contains(set_cat_name(std::string(33, 'a')), "size_categories[0].name");

  EXPECT_TRUE(parse_experiment(mutate_json(kValidExperimentJson,
                                           [](nlohmann::json& j) { j["warmup_days"] = 0; }),
                               "/tmp/test/exp.json")
                  .has_value());
  expect_parse_error_contains(
      mutate_json(kValidExperimentJson, [](nlohmann::json& j) { j["warmup_days"] = -1; }),
      "warmup_days");
  EXPECT_TRUE(parse_experiment(mutate_json(kValidExperimentJson,
                                           [](nlohmann::json& j) { j["train_fraction"] = 0.0001; }),
                               "/tmp/test/exp.json")
                  .has_value());
  EXPECT_TRUE(parse_experiment(mutate_json(kValidExperimentJson,
                                           [](nlohmann::json& j) { j["train_fraction"] = 0.9999; }),
                               "/tmp/test/exp.json")
                  .has_value());
  expect_parse_error_contains(
      mutate_json(kValidExperimentJson, [](nlohmann::json& j) { j["train_fraction"] = 0.0; }),
      "train_fraction");
  expect_parse_error_contains(
      mutate_json(kValidExperimentJson, [](nlohmann::json& j) { j["train_fraction"] = 1.0; }),
      "train_fraction");
  EXPECT_TRUE(parse_experiment(mutate_json(kValidExperimentJson,
                                           [](nlohmann::json& j) {
                                             j.erase("train_fraction");
                                             j["split_day"] = 0;
                                           }),
                               "/tmp/test/exp.json")
                  .has_value());
  expect_parse_error_contains(mutate_json(kValidExperimentJson,
                                          [](nlohmann::json& j) {
                                            j.erase("train_fraction");
                                            j["split_day"] = -1;
                                          }),
                              "split_day");
  EXPECT_TRUE(parse_experiment(mutate_json(kValidExperimentJson,
                                           [](nlohmann::json& j) {
                                             j["alpha_grid"] =
                                                 nlohmann::json::array({0.0001, 0.9999});
                                           }),
                               "/tmp/test/exp.json")
                  .has_value());
  expect_parse_error_contains(
      mutate_json(kValidExperimentJson,
                  [](nlohmann::json& j) { j["alpha_grid"] = nlohmann::json::array(); }),
      "alpha_grid");
  expect_parse_error_contains(
      mutate_json(kValidExperimentJson,
                  [](nlohmann::json& j) { j["alpha_grid"] = nlohmann::json::array({0.0}); }),
      "alpha_grid");
  expect_parse_error_contains(
      mutate_json(kValidExperimentJson,
                  [](nlohmann::json& j) { j["alpha_grid"] = nlohmann::json::array({1.0}); }),
      "alpha_grid");
  EXPECT_TRUE(parse_experiment(mutate_json(kValidExperimentJson,
                                           [](nlohmann::json& j) { j["refine_rounds"] = 0; }),
                               "/tmp/test/exp.json")
                  .has_value());
  expect_parse_error_contains(
      mutate_json(kValidExperimentJson, [](nlohmann::json& j) { j["refine_rounds"] = -1; }),
      "refine_rounds");
  EXPECT_TRUE(parse_experiment(
                  mutate_json(kValidExperimentJson, [](nlohmann::json& j) { j["refine_top"] = 1; }),
                  "/tmp/test/exp.json")
                  .has_value());
  expect_parse_error_contains(
      mutate_json(kValidExperimentJson, [](nlohmann::json& j) { j["refine_top"] = 0; }),
      "refine_top");
  EXPECT_TRUE(parse_experiment(mutate_json(kValidExperimentJson,
                                           [](nlohmann::json& j) { j["refine_points"] = 1; }),
                               "/tmp/test/exp.json")
                  .has_value());
  expect_parse_error_contains(
      mutate_json(kValidExperimentJson, [](nlohmann::json& j) { j["refine_points"] = 0; }),
      "refine_points");
  expect_parse_error_contains(
      mutate_json(kValidExperimentJson, [](nlohmann::json& j) { j["theta_grid"]["min"] = 0.0; }),
      "theta_grid.min");
  expect_parse_error_contains(
      mutate_json(kValidExperimentJson, [](nlohmann::json& j) { j["theta_grid"]["max"] = 0.0001; }),
      "theta_grid.max");
  expect_parse_error_contains(
      mutate_json(kValidExperimentJson,
                  [](nlohmann::json& j) { j["theta_grid"]["rel_step"] = 0.0; }),
      "theta_grid.rel_step");
  EXPECT_TRUE(
      parse_experiment(mutate_json(kValidExperimentJson,
                                   [](nlohmann::json& j) { j["theta_grid"]["max_points"] = 2; }),
                       "/tmp/test/exp.json")
          .has_value());
  expect_parse_error_contains(
      mutate_json(kValidExperimentJson,
                  [](nlohmann::json& j) { j["theta_grid"]["max_points"] = 1; }),
      "theta_grid.max_points");
  expect_parse_error_contains(mutate_json(kValidExperimentJson,
                                          [](nlohmann::json& j) {
                                            j["theta_grid"]["extra"] = nlohmann::json::array({0.0});
                                          }),
                              "theta_grid.extra");
  EXPECT_TRUE(parse_experiment(mutate_json(kValidExperimentJson,
                                           [](nlohmann::json& j) { j["k_per_alpha"] = 1; }),
                               "/tmp/test/exp.json")
                  .has_value());
  expect_parse_error_contains(
      mutate_json(kValidExperimentJson, [](nlohmann::json& j) { j["k_per_alpha"] = 0; }),
      "k_per_alpha");
  EXPECT_TRUE(
      parse_experiment(mutate_json(kValidExperimentJson, [](nlohmann::json& j) { j["top_k"] = 1; }),
                       "/tmp/test/exp.json")
          .has_value());
  expect_parse_error_contains(
      mutate_json(kValidExperimentJson, [](nlohmann::json& j) { j["top_k"] = 0; }), "top_k");
  EXPECT_TRUE(parse_experiment(mutate_json(kValidExperimentJson,
                                           [](nlohmann::json& j) { j["cd"]["restarts"] = 1; }),
                               "/tmp/test/exp.json")
                  .has_value());
  expect_parse_error_contains(
      mutate_json(kValidExperimentJson, [](nlohmann::json& j) { j["cd"]["restarts"] = 0; }),
      "cd.restarts");
  EXPECT_TRUE(parse_experiment(mutate_json(kValidExperimentJson,
                                           [](nlohmann::json& j) { j["cd"]["max_rounds"] = 1; }),
                               "/tmp/test/exp.json")
                  .has_value());
  expect_parse_error_contains(
      mutate_json(kValidExperimentJson, [](nlohmann::json& j) { j["cd"]["max_rounds"] = 0; }),
      "cd.max_rounds");
  EXPECT_TRUE(parse_experiment(mutate_json(kValidExperimentJson,
                                           [](nlohmann::json& j) { j["max_objects"] = 1; }),
                               "/tmp/test/exp.json")
                  .has_value());
  expect_parse_error_contains(
      mutate_json(kValidExperimentJson, [](nlohmann::json& j) { j["max_objects"] = 0; }),
      "max_objects");
  EXPECT_TRUE(parse_experiment(mutate_json(kValidExperimentJson,
                                           [](nlohmann::json& j) { j["max_records"] = 1; }),
                               "/tmp/test/exp.json")
                  .has_value());
  expect_parse_error_contains(
      mutate_json(kValidExperimentJson, [](nlohmann::json& j) { j["max_records"] = 0; }),
      "max_records");

  // cd.seed = 0 is explicitly valid; raw "-0" must be rejected as uint64.
  const auto seed_zero = parse_experiment(
      mutate_json(kValidExperimentJson, [](nlohmann::json& j) { j["cd"]["seed"] = 0; }),
      "/tmp/test/exp.json");
  ASSERT_TRUE(seed_zero.has_value()) << seed_zero.error().message;
  EXPECT_EQ(seed_zero->cd.seed, 0U);
  std::string neg_zero_seed(kValidExperimentJson);
  const auto seed_pos = neg_zero_seed.find("\"seed\": 123");
  ASSERT_NE(seed_pos, std::string::npos);
  neg_zero_seed.replace(seed_pos, 11, "\"seed\": -0");
  expect_parse_error_contains(neg_zero_seed, "cd.seed");

  // Directory load returns an error instead of throwing.
  EXPECT_FALSE(load_experiment(std::filesystem::temp_directory_path()).has_value());
}

TEST(Config, LoadsExamplesAndResolvesRelativePaths) {
  const std::filesystem::path example_dir(TIERING_ALGO_EXAMPLE_DIR);
  for (const auto& name :
       {"experiment.archive.json", "experiment.mixed.json", "experiment.periodic.json"}) {
    const auto exp = load_experiment(example_dir / name);
    ASSERT_TRUE(exp.has_value()) << name << ": " << exp.error().message;
    EXPECT_TRUE(std::filesystem::path(exp->resolved_cost).is_absolute());
    EXPECT_TRUE(std::filesystem::path(exp->resolved_base_policy).is_absolute());
    EXPECT_TRUE(std::filesystem::path(exp->resolved_gen_config).is_absolute());
    EXPECT_TRUE(std::filesystem::exists(exp->resolved_cost));
    EXPECT_TRUE(std::filesystem::exists(exp->resolved_base_policy));
    EXPECT_TRUE(std::filesystem::exists(exp->resolved_gen_config));
  }

  TempDir dir("config_rel");
  const auto exp_file = dir.path() / "exp.json";
  {
    std::ofstream out(exp_file);
    out << kValidExperimentJson;
  }
  const auto prev = std::filesystem::current_path();
  std::filesystem::current_path(dir.path().parent_path());
  const auto rel = dir.path().filename() / "exp.json";
  const auto loaded = load_experiment(rel);
  std::filesystem::current_path(prev);

  ASSERT_TRUE(loaded.has_value()) << loaded.error().message;
  EXPECT_TRUE(std::filesystem::path(loaded->resolved_cost).is_absolute());
  EXPECT_TRUE(std::filesystem::path(loaded->resolved_base_policy).is_absolute());
  EXPECT_TRUE(std::filesystem::path(loaded->resolved_gen_config).is_absolute());
  EXPECT_EQ(loaded->resolved_cost, (dir.path() / "cost.json").lexically_normal().string());
}

TEST(Config, ResolvesObjectiveAndMatchesGoWindowsGolden) {
  const auto exp = parse_experiment(kValidExperimentJson, "/tmp/test/exp.json");
  ASSERT_TRUE(exp.has_value()) << exp.error().message;

  auto make_tier = [](std::string sc) {
    Tier t;
    t.storage_class = std::move(sc);
    return t;
  };
  Policy pol;
  pol.tiers = {make_tier("STANDARD"), make_tier("COLD"), make_tier("GLACIER")};
  const auto resolved = resolve_objective(*exp, pol);
  ASSERT_TRUE(resolved.has_value()) << resolved.error().message;
  ASSERT_EQ(resolved->constraints.size(), 1U);
  EXPECT_EQ(resolved->constraints[0].tier_from_idx, 1);

  // tier_from pointing to tier 0 or unknown tier fails
  Experiment bad_exp = *exp;
  bad_exp.objective.constraints[0].tier_from = "STANDARD";
  EXPECT_FALSE(resolve_objective(bad_exp, pol).has_value());
  bad_exp.objective.constraints[0].tier_from = "MISSING";
  EXPECT_FALSE(resolve_objective(bad_exp, pol).has_value());

  // Windows golden file generated from Go
  const std::filesystem::path golden =
      std::filesystem::path(TIERING_ALGO_FIXTURE_DIR) / "go_windows_golden.txt";
  std::ifstream in(golden);
  ASSERT_TRUE(in.is_open()) << golden;

  std::string line;
  std::size_t tf_rows = 0;
  std::size_t sd_rows = 0;
  while (std::getline(in, line)) {
    std::istringstream iss(line);
    std::string mode;
    std::int64_t warmup = 0;
    std::int64_t n_days = 0;
    std::string param;
    int ok = 0;
    std::int64_t start = 0;
    std::int64_t train_start = 0;
    std::int64_t split = 0;
    std::int64_t end = 0;
    ASSERT_TRUE(iss >> mode >> warmup >> n_days >> param >> ok >> start >> train_start >> split >>
                end)
        << line;

    Experiment wexp;
    wexp.warmup_days = warmup;
    if (mode == "tf") {
      const std::uint64_t raw = std::stoull(param, nullptr, 16);
      wexp.train_fraction = std::bit_cast<double>(raw);
      ++tf_rows;
    } else if (mode == "sd") {
      wexp.split_day = std::stoll(param);
      ++sd_rows;
    } else {
      FAIL() << "unknown window mode: " << line;
    }
    TraceMeta meta;
    meta.n_days = n_days;
    const auto win = compute_windows(wexp, meta);
    ASSERT_EQ(win.has_value(), ok == 1) << line;
    if (ok == 1) {
      EXPECT_EQ(win->start, start) << line;
      EXPECT_EQ(win->train_start, train_start) << line;
      EXPECT_EQ(win->split, split) << line;
      EXPECT_EQ(win->end, end) << line;
    }
  }
  EXPECT_EQ(tf_rows, 576U);
  EXPECT_EQ(sd_rows, 19U);
}

TEST(Config, ComputeWindowsHandlesOverflowAndInvalidInputs) {
  auto make_meta = [](std::int64_t n_days) {
    TraceMeta meta;
    meta.n_days = n_days;
    return meta;
  };

  Experiment both;
  both.train_fraction = 0.5;
  both.split_day = 10;
  EXPECT_FALSE(compute_windows(both, make_meta(20)).has_value());

  Experiment neither;
  EXPECT_FALSE(compute_windows(neither, make_meta(20)).has_value());

  Experiment neg_warmup;
  neg_warmup.warmup_days = -5;
  neg_warmup.train_fraction = 0.5;
  EXPECT_FALSE(
      compute_windows(neg_warmup, make_meta(std::numeric_limits<std::int64_t>::max())).has_value());

  Experiment huge;
  huge.warmup_days = 10;
  huge.train_fraction = 1.0;
  EXPECT_FALSE(
      compute_windows(huge, make_meta(std::numeric_limits<std::int64_t>::max())).has_value());
}

}  // namespace
}  // namespace tiering::algo
