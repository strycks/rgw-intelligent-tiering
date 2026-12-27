// SPDX-License-Identifier: LGPL-2.1-or-later
#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

#include "json_compare.h"
#include "temp_dir.h"
#include "tiering/algo/aggregate.h"
#include "tiering/algo/artifact.h"
#include "tiering/algo/config.h"
#include "tiering/algo/cost.h"
#include "tiering/algo/fast.h"
#include "tiering/algo/fullsim.h"
#include "tiering/algo/gen.h"
#include "tiering/algo/trace.h"
#include "tiering/algo/viterbi.h"
#include "tiering/policy_json.h"

namespace tiering::algo::fast {
namespace {
template <class Artifact>
void compare_example(const Artifact& artifact, const std::string& expected,
                     const std::string& name) {
  auto bytes = encode_artifact(artifact);
  ASSERT_TRUE(bytes) << bytes.error().message;
  auto digest = bytes_sha256(*bytes).value();
  if (digest == expected) {
    return;
  }
  // The build and temporary directories can be memory-backed and discarded after testing.
  auto path = std::filesystem::path(TIERING_ALGO_EXAMPLE_DIR).parent_path().parent_path() /
              "build-golden-failures" / name;
  std::filesystem::create_directories(path.parent_path());
  auto saved = write_artifact(path, artifact);
  ASSERT_TRUE(saved) << path << ": " << saved.error().message;
  ADD_FAILURE() << "Expected " << expected << ", got " << digest << ". Output saved to " << path;
}
}  // namespace

TEST(SweepExamples, TinyTraceMatchesGoThroughFullSimulation) {
  auto exp = load_experiment(TIERING_ALGO_FIXTURE_DIR "/experiment.tiny.json").value();
  auto model = load_cost_model(exp.resolved_cost).value();
  auto policy =
      parse_policy(nlohmann::json::parse(std::ifstream(exp.resolved_base_policy))).value();
  auto grid = build_theta_grid(exp.theta_grid, policy).value();
  TempDir dir("tiny");
  auto gen = load_generator_config(exp.resolved_gen_config).value();
  ASSERT_TRUE(generate_trace(gen.config, gen.sha256, dir.path()));
  auto trace = load_trace(dir.path() / "trace.csv.gz").value();
  auto windows = compute_windows(exp, trace.meta).value();
  const auto& category = exp.size_categories.front();
  auto data = build_dataset(trace, category.size_bytes).value();
  const std::vector<std::string> tiers{"STANDARD", "COLD", "GLACIER"};
  auto opt = compute_opt_summary(data, model, tiers, 0, tiers.front(), windows).value();
  auto result = sweep(data, model, policy, 0, windows, grid, exp, &opt).value();
  result.schema = kSchemaSweepV3;
  result.category = {category.name, category.size_bytes};
  auto sweep_bytes = encode_artifact(result);
  ASSERT_TRUE(sweep_bytes) << sweep_bytes.error().message;
  // Go's math.Pow differs from std::pow in the last digits of theta_grid (max observed < 1e-15).
  test_util::expect_json_gz_near(*sweep_bytes,
                                 TIERING_ALGO_FIXTURE_DIR "/go_tiny_run/4KiB_sweep.json.gz", 1e-14);
  auto full =
      execute_simulate(exp, data, model, policy, windows, result, opt, {}, category).value();
  compare_example(full, "f115dce8e43e0188c245c0427bae55798034f425245d11765bcc2df8a0131531",
                  "tiny-full.json");
}

// Run with cmake --preset release -DTIERING_SWEEP_GOLDENS=ON, then build and ctest -R SweepGoldens.
TEST(SweepExamples, DISABLED_MatchesGoForEveryCategoryAndWorkerCount) {
  std::ifstream hashes(TIERING_ALGO_FIXTURE_DIR "/sweep.sha256");
  ASSERT_TRUE(hashes);
  std::ifstream full_hashes(TIERING_ALGO_FIXTURE_DIR "/full.sha256");
  ASSERT_TRUE(full_hashes);
  for (const std::string name : {"archive", "mixed", "periodic"}) {
    auto exp = load_experiment(std::filesystem::path(TIERING_ALGO_EXAMPLE_DIR) /
                               ("experiment." + name + ".json"))
                   .value();
    auto model = load_cost_model(exp.resolved_cost).value();
    auto policy =
        parse_policy(nlohmann::json::parse(std::ifstream(exp.resolved_base_policy))).value();
    auto grid = build_theta_grid(exp.theta_grid, policy).value();
    std::vector<std::string> tiers;
    tiers.reserve(policy.tiers.size());
    for (const auto& tier : policy.tiers) {
      tiers.push_back(tier.storage_class);
    }
    TempDir dir(name);
    auto gen = load_generator_config(exp.resolved_gen_config).value();
    ASSERT_TRUE(generate_trace(gen.config, gen.sha256, dir.path()));
    auto trace = load_trace(dir.path() / "trace.csv.gz", exp.max_objects).value();
    auto windows = compute_windows(exp, trace.meta).value();
    for (const auto& category : exp.size_categories) {
      std::string digest, path;
      ASSERT_TRUE(hashes >> digest >> path);
      ASSERT_EQ(path, name + "/" + category.name + ".json");
      std::string full_digest, full_path;
      ASSERT_TRUE(full_hashes >> full_digest >> full_path);
      ASSERT_EQ(path, full_path);
      auto data = build_dataset(trace, category.size_bytes).value();
      auto opt = compute_opt_summary(data, model, tiers, 0, tiers[0], windows).value();
      for (int workers : {1, 2, 8}) {
        SCOPED_TRACE(path + " workers=" + std::to_string(workers));
        exp.workers = workers;
        auto result = sweep(data, model, policy, 0, windows, grid, exp, &opt);
        if (!result) {
          ADD_FAILURE() << result.error().message;
          continue;
        }
        result->schema = kSchemaSweepV3;
        result->category = {category.name, category.size_bytes};
        auto prefix = name + "-" + category.name + "-" + std::to_string(workers);
        compare_example(*result, digest, prefix + "-sweep.json");
        auto full = execute_simulate(exp, data, model, policy, windows, *result, opt, {}, category);
        if (!full) {
          ADD_FAILURE() << full.error().message;
          continue;
        }
        compare_example(*full, full_digest, prefix + "-full.json");
      }
    }
  }
}
}  // namespace tiering::algo::fast
