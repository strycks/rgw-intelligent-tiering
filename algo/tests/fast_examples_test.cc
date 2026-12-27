// SPDX-License-Identifier: LGPL-2.1-or-later
#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

#include "json_compare.h"
#include "tiering/algo/aggregate.h"
#include "tiering/algo/artifact.h"
#include "tiering/algo/config.h"
#include "tiering/algo/cost.h"
#include "tiering/algo/fast.h"
#include "tiering/algo/fullsim.h"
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
  auto trace = load_trace(TIERING_ALGO_FIXTURE_DIR "/go_tiny_trace/trace.csv.gz").value();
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
}  // namespace tiering::algo::fast
