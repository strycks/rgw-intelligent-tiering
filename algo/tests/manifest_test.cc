// SPDX-License-Identifier: LGPL-2.1-or-later
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <ios>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>

#include "artifact_test_helpers.h"
#include "temp_dir.h"
#include "tiering/algo/artifact.h"
#include "tiering/algo/config.h"
#include "tiering/algo/cost.h"
#include "tiering/algo/report.h"
#include "tiering/algo/trace.h"
#include "tiering/file_io.h"
#include "tiering/policy.h"
#include "tiering/policy_json.h"
#include "tiering/strict_json.h"

namespace tiering::algo {
namespace {

using artifact_test::check_golden_round_trip;
using artifact_test::read_fixture;
using ::testing::HasSubstr;

constexpr std::string_view kDummySha =
    "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";

void write_text(const std::filesystem::path& path, std::string_view content) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  ASSERT_TRUE(out.is_open()) << path;
  out.write(content.data(), static_cast<std::streamsize>(content.size()));
  ASSERT_TRUE(out.good()) << path;
}

bool is_lower_hex_40(std::string_view s) {
  if (s.size() != 40) {
    return false;
  }
  for (const char c : s) {
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
      return false;
    }
  }
  return true;
}

ManifestData make_valid_manifest() {
  const std::string exp_json = R"({
    "schema": "rgw-tiering-algo/experiment/v3",
    "trace": "/absolute/trace.csv.gz",
    "cost": "/absolute/cost.json",
    "base_policy": "/absolute/base_policy.json",
    "size_categories": [{"name": "4KiB", "size_bytes": 4096}],
    "warmup_days": 0,
    "train_fraction": 0.5,
    "objective": {"minimize": "total_cost", "constraints": []},
    "alpha_grid": [0.1, 0.5],
    "refine_rounds": 0,
    "refine_top": 2,
    "refine_points": 5,
    "theta_grid": {"min": 0.01, "max": 10.0, "rel_step": 0.1, "max_points": 50},
    "k_per_alpha": 2,
    "top_k": 5,
    "cd": {"restarts": 1, "max_rounds": 1, "seed": 42},
    "workers": 1,
    "max_objects": 1000,
    "max_records": 10000
  })";
  ManifestData m;
  m.schema = std::string(kSchemaManifestV4);
  m.run_id = "RUN_20261009";
  m.simulator_revision = "unknown";
  m.vcs_modified = false;
  m.compiler = "GNU 13.3.0";
  m.tiers = {"STANDARD", "COLD"};
  m.base_defer_days = 1;
  m.base_max_eval_horizon_days = 100;
  m.experiment_resolved = exp_json;
  m.inputs = {
      {"experiment", ManifestInputItem{.path = "/path/exp.json", .sha256 = std::string(kDummySha)}},
      {"cost", ManifestInputItem{.path = "/path/cost.json", .sha256 = std::string(kDummySha)}},
      {"base_policy",
       ManifestInputItem{.path = "/path/policy.json", .sha256 = std::string(kDummySha)}},
      {"trace", ManifestInputItem{.path = "/path/trace.csv.gz", .sha256 = std::string(kDummySha)}},
      {"trace_meta",
       ManifestInputItem{.path = "/path/trace.meta.json", .sha256 = std::string(kDummySha)}},
  };
  m.cost_source = "test";
  m.cost_unit = "cu";
  m.cost_unit_note = "cents";
  m.cost_example = true;
  return m;
}

TEST(Manifest, GoldenV4ManifestsRoundTripByteForByte) {
  for (const std::string_view name : {
           "report_runs/2tier_infeasible/manifest.json",
           "report_runs/3tier_recency/manifest.json",
           "report_runs/4tier_recency/manifest.json",
       }) {
    check_golden_round_trip<ManifestData>(name, kSchemaManifestV4);
  }
}

TEST(Manifest, RejectsV3ManifestWithWrongSchemaError) {
  const std::string valid_v4 = read_fixture("report_runs/3tier_recency/manifest.json");
  auto doc = nlohmann::ordered_json::parse(valid_v4);
  doc["schema"] = "rgw-tiering-algo/manifest/v3";
  const auto res = parse_artifact<ManifestData>(doc.dump(), kSchemaManifestV4);
  ASSERT_FALSE(res.has_value());
  EXPECT_THAT(res.error().message, HasSubstr("schema mismatch"));

  ManifestData m = make_valid_manifest();
  m.schema = "rgw-tiering-algo/manifest/v3";
  const auto vres = validate_artifact(m);
  ASSERT_FALSE(vres.has_value());
  EXPECT_THAT(vres.error().message, HasSubstr("schema mismatch"));
}

TEST(Manifest, GeneratedFieldMutationsMatchSchema) {
  const std::string text = read_fixture("report_runs/3tier_recency/manifest.json");
  ASSERT_TRUE(parse_artifact<ManifestData>(text, kSchemaManifestV4).has_value());
  const nlohmann::ordered_json root = nlohmann::ordered_json::parse(text);

  // Stop at experiment_resolved (raw JSON checked by experiment parser) and check each manifest
  // field plus nested inputs["experiment"] fields for missing, null, wrong type, unknown neighbor.
  for (const auto& [key, val] : root.items()) {
    const bool is_nullable = (key == "vcs_modified");
    {
      auto mut = root;
      mut.erase(key);
      const auto res = parse_artifact<ManifestData>(mut.dump(), kSchemaManifestV4);
      ASSERT_FALSE(res.has_value()) << "missing " << key;
      EXPECT_THAT(res.error().message, HasSubstr(key));
    }
    {
      auto mut = root;
      mut[key] = nullptr;
      const auto res = parse_artifact<ManifestData>(mut.dump(), kSchemaManifestV4);
      if (is_nullable) {
        EXPECT_TRUE(res.has_value()) << "null " << key << ": " << res.error().message;
      } else {
        ASSERT_FALSE(res.has_value()) << "non-null " << key;
        EXPECT_THAT(res.error().message, HasSubstr(key));
      }
    }
    if (!val.is_null()) {
      auto mut = root;
      mut[key] = val.is_string() ? nlohmann::ordered_json(123) : nlohmann::ordered_json("wrong");
      const auto res = parse_artifact<ManifestData>(mut.dump(), kSchemaManifestV4);
      ASSERT_FALSE(res.has_value()) << "wrong type " << key;
      EXPECT_THAT(res.error().message, HasSubstr(key));
    }
  }
  {
    auto mut = root;
    mut["extra_unknown_field"] = "bad";
    const auto res = parse_artifact<ManifestData>(mut.dump(), kSchemaManifestV4);
    ASSERT_FALSE(res.has_value());
    EXPECT_THAT(res.error().message, HasSubstr("extra_unknown_field"));
  }
  for (const std::string sub : {"path", "sha256"}) {
    {
      auto mut = root;
      mut["inputs"]["experiment"].erase(sub);
      const auto res = parse_artifact<ManifestData>(mut.dump(), kSchemaManifestV4);
      ASSERT_FALSE(res.has_value()) << "missing inputs[experiment]." << sub;
      EXPECT_THAT(res.error().message, HasSubstr(sub));
    }
    {
      auto mut = root;
      mut["inputs"]["experiment"][sub] = nullptr;
      const auto res = parse_artifact<ManifestData>(mut.dump(), kSchemaManifestV4);
      ASSERT_FALSE(res.has_value()) << "null inputs[experiment]." << sub;
      EXPECT_THAT(res.error().message, HasSubstr(sub));
    }
    {
      auto mut = root;
      mut["inputs"]["experiment"][sub] = 42;
      const auto res = parse_artifact<ManifestData>(mut.dump(), kSchemaManifestV4);
      ASSERT_FALSE(res.has_value()) << "wrong type inputs[experiment]." << sub;
      EXPECT_THAT(res.error().message, HasSubstr(sub));
    }
  }
  {
    auto mut = root;
    mut["inputs"]["experiment"]["unknown_neighbor"] = 1;
    const auto res = parse_artifact<ManifestData>(mut.dump(), kSchemaManifestV4);
    ASSERT_FALSE(res.has_value());
    EXPECT_THAT(res.error().message, HasSubstr("unknown_neighbor"));
  }
  {
    auto mut = root;
    mut["inputs"]["experiment"] = nullptr;
    const auto res = parse_artifact<ManifestData>(mut.dump(), kSchemaManifestV4);
    ASSERT_FALSE(res.has_value());
    EXPECT_THAT(res.error().message, HasSubstr("inputs[experiment]"));
  }
}

TEST(Manifest, ValidatesExperimentResolvedAndRequiredInputs) {
  const ManifestData base = make_valid_manifest();
  ASSERT_TRUE(validate_artifact(base).has_value());

  const auto mutate_exp = [&](const auto& fn) {
    ManifestData m = base;
    auto exp = nlohmann::ordered_json::parse(m.experiment_resolved);
    fn(exp);
    m.experiment_resolved = exp.dump();
    return m;
  };

  {
    const ManifestData m = mutate_exp([](auto& e) { e.erase("alpha_grid"); });
    const auto res = validate_artifact(m);
    ASSERT_FALSE(res.has_value());
    EXPECT_THAT(res.error().message, HasSubstr("alpha_grid"));
  }
  {
    const ManifestData m = mutate_exp([](auto& e) { e["unknown_key"] = "bad"; });
    const auto res = validate_artifact(m);
    ASSERT_FALSE(res.has_value());
    EXPECT_THAT(res.error().message, HasSubstr("unknown_key"));
  }
  {
    const ManifestData m = mutate_exp([](auto& e) { e["objective"] = nullptr; });
    const auto res = validate_artifact(m);
    ASSERT_FALSE(res.has_value());
    EXPECT_THAT(res.error().message, HasSubstr("objective"));
  }
  {
    const ManifestData m = mutate_exp([](auto& e) { e["cost"] = "cost.json"; });
    const auto res = validate_artifact(m);
    ASSERT_FALSE(res.has_value());
    EXPECT_THAT(res.error().message, HasSubstr("experiment_resolved.cost: path not absolute"));
  }
  {
    ManifestData m = base;
    m.tiers = {"STANDARD"};
    const auto res = validate_artifact(m);
    ASSERT_FALSE(res.has_value());
    EXPECT_THAT(res.error().message, HasSubstr("tiers"));
  }
  for (const std::string req : {"experiment", "cost", "base_policy", "trace", "trace_meta"}) {
    ManifestData m = base;
    m.inputs.erase(req);
    const auto res = validate_artifact(m);
    ASSERT_FALSE(res.has_value());
    EXPECT_THAT(res.error().message, HasSubstr(req));
  }
}

TEST(Manifest, GenerateManifestPopulatesBuildInfoAndInputHashes) {
  TempDir tmp("manifest_gen");
  const auto cost_src = std::string(TIERING_ALGO_EXAMPLE_DIR) + "/cost.aws-us-east-1.json";
  const auto cost_path = tmp.path() / "cost.json";
  const auto cost_text = read_file(cost_src);
  ASSERT_TRUE(cost_text.has_value());
  write_text(cost_path, cost_text.value_or(""));
  const auto cm_res = load_cost_model(cost_path);
  ASSERT_TRUE(cm_res.has_value()) << cm_res.error().message;
  const CostModel cm = cm_res.value_or(CostModel{});

  const std::string pol_json =
      R"({"ewma_alpha":0.5,"tiers":[{"storage_class":"STANDARD","also_matches":[],)"
      R"("min_score":1},{"storage_class":"COLD","also_matches":[],"min_score":0}],)"
      R"("min_object_size_bytes":0,"defer_days":1,"max_eval_horizon_days":30})";
  const auto pol_path = tmp.path() / "policy.json";
  write_text(pol_path, pol_json);
  const auto pol_doc = parse_strict_json(pol_json, /*allow_null=*/false);
  ASSERT_TRUE(pol_doc.has_value());
  const auto pol_res = parse_policy(pol_doc.value_or(nlohmann::json::object()));
  ASSERT_TRUE(pol_res.has_value());
  const Policy pol = pol_res.value_or(Policy{});

  const auto trace_path = tmp.path() / "trace.csv.gz";
  write_text(trace_path, "fake_trace_data");
  const auto meta_path = tmp.path() / "trace.meta.json";
  write_text(meta_path, "{}");

  const std::string exp_json =
      std::string(R"({"schema":"rgw-tiering-algo/experiment/v3","trace":"trace.csv.gz",)") +
      R"("cost":"cost.json","base_policy":"policy.json",)" +
      R"("size_categories":[{"name":"4KiB","size_bytes":4096}],"warmup_days":0,)" +
      R"("train_fraction":0.5,"objective":{"minimize":"total_cost","constraints":[]},)" +
      R"("alpha_grid":[0.5],"refine_rounds":0,"refine_top":1,"refine_points":2,)" +
      R"("theta_grid":{"min":0.1,"max":1.0,"rel_step":1.0,"max_points":10},)" +
      R"("k_per_alpha":1,"top_k":1,"cd":{"restarts":1,"max_rounds":1,"seed":1},)" +
      R"("workers":1,"max_objects":100,"max_records":1000})";
  const auto exp_path = tmp.path() / "exp.json";
  write_text(exp_path, exp_json);
  const auto exp_res = load_experiment(exp_path);
  ASSERT_TRUE(exp_res.has_value()) << exp_res.error().message;
  const Experiment exp = exp_res.value_or(Experiment{});

  const auto dotted_exp_path = tmp.path() / "." / "other" / ".." / "exp.json";
  std::filesystem::create_directory(tmp.path() / "other");
  const auto manifest = generate_manifest("RUN_TEST", dotted_exp_path, exp, cm, pol, meta_path);
  ASSERT_TRUE(manifest.has_value()) << manifest.error().message;
  const ManifestData m = manifest.value_or(ManifestData{});
  EXPECT_EQ(m.schema, kSchemaManifestV4);
  EXPECT_EQ(m.run_id, "RUN_TEST");
  EXPECT_EQ(m.cost_source, cm.source);
  EXPECT_FALSE(m.compiler.empty());
  EXPECT_TRUE(m.simulator_revision == "unknown" || is_lower_hex_40(m.simulator_revision));
  if (m.simulator_revision == "unknown") {
    EXPECT_FALSE(m.vcs_modified.has_value());
  }
  // Never emit the Go simulator's hardcoded Reef SHA.
  EXPECT_NE(m.simulator_revision, "a5b0e13f9c96f3b45f596a95ad098f51ca0ccce1");

  ASSERT_TRUE(m.inputs.contains("experiment"));
  EXPECT_EQ(m.inputs.at("experiment").path, exp_path.string());
  ASSERT_TRUE(m.inputs.contains("trace"));
  const auto expected_trace_sha = file_sha256(trace_path);
  ASSERT_TRUE(expected_trace_sha.has_value());
  EXPECT_EQ(m.inputs.at("trace").sha256, expected_trace_sha.value_or(""));

  const auto encoded = encode_artifact(m);
  ASSERT_TRUE(encoded.has_value()) << encoded.error().message;
  EXPECT_THAT(encoded.value_or(""), ::testing::Not(HasSubstr("agentsnap_snapshot")));
  EXPECT_THAT(encoded.value_or(""), ::testing::Not(HasSubstr("go_version")));
  const auto decoded = parse_artifact<ManifestData>(encoded.value_or(""), kSchemaManifestV4);
  ASSERT_TRUE(decoded.has_value()) << decoded.error().message;
  EXPECT_EQ(decoded.value_or(ManifestData{}).run_id, "RUN_TEST");
  EXPECT_EQ(decoded.value_or(ManifestData{}).compiler, m.compiler);
}

}  // namespace
}  // namespace tiering::algo
