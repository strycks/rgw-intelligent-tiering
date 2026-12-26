// SPDX-License-Identifier: LGPL-2.1-or-later
#include <expected>
#include <filesystem>
#include <map>
#include <string>
#include <tuple>
#include <utility>

#include "tiering/algo/aggregate.h"
#include "tiering/algo/artifact.h"
#include "tiering/algo/config.h"
#include "tiering/algo/cost.h"
#include "tiering/algo/fast.h"
#include "tiering/algo/fullsim.h"
#include "tiering/error.h"
#include "tiering/policy.h"

namespace tiering::algo {
namespace {
double compare_window(WindowMetrics& exact, WindowMetrics& simulated, double optimum) {
  if (optimum > 0) {
    exact.ratio_to_opt = exact.total / optimum;
    simulated.ratio_to_opt = simulated.total / optimum;
  }
  return exact.total - simulated.total;
}
}  // namespace

Result<FullData> execute_simulate(const Experiment& exp, const Dataset& data,
                                  const CostModel& model, const Policy& policy, Windows windows,
                                  const SweepData& sweep, const OPTData& opt,
                                  const std::map<std::string, std::string>& labels,
                                  const SizeCategory& category,
                                  const std::filesystem::path& out_path) {
  if (policy.tiers.empty()) {
    return fail(ErrorKind::kInvalid, "missing initial tier");
  }
  auto pre = preprocess(data);
  if (!pre) {
    return std::unexpected(pre.error());
  }
  auto objective = resolve_objective(exp, policy);
  if (!objective) {
    return fail(objective.error().kind, "resolve objective: " + objective.error().message);
  }
  SimulationConfig cfg;
  cfg.cost_model = &model;
  cfg.base_policy = policy;
  cfg.warmup_days = exp.warmup_days;
  cfg.split_day = windows.split;
  cfg.labels = labels;

  FullData full;
  full.schema = kSchemaFullV3;
  full.category = {category.name, category.size_bytes};
  full.windows = {windows.train_start, windows.split, windows.end};
  full.tiers.reserve(policy.tiers.size());
  for (const auto& tier : policy.tiers) {
    full.tiers.push_back(tier.storage_class);
  }
  full.initial_tier = full.tiers.front();

  auto candidates = build_candidate_list(policy, sweep.top_k);
  full.candidates.reserve(candidates.size());
  for (auto& candidate : candidates) {
    auto run = run_candidate(data, &*pre, cfg, candidate);
    if (!run) {
      return fail(run.error().kind,
                  "simulation failed for candidate " + candidate.id + ": " + run.error().message,
                  run.error().code);
    }
    // The baseline may have a minimum size that was never evaluated during the sweep.
    auto exact = fast::evaluate(data, model, full.tiers, 0, candidate.alpha, candidate.theta,
                                candidate.min_object_size_bytes, windows);
    if (!exact) {
      return fail(
          exact.error().kind,
          "layer A evaluate failed for candidate " + candidate.id + ": " + exact.error().message,
          exact.error().code);
    }
    auto& sim = run->result;
    auto& out = full.candidates.emplace_back();
    out.id = std::move(candidate.id);
    out.alpha = candidate.alpha;
    out.theta = std::move(candidate.theta);
    out.min_object_size_bytes = candidate.min_object_size_bytes;
    out.is_baseline = candidate.is_baseline;
    out.train = std::move(sim.train);
    out.test = std::move(sim.test);
    std::tie(out.feasible, out.violation) = fast::check_feasibility(*objective, out.train);
    out.feasible_test = fast::check_feasibility(*objective, out.test).first;
    out.layer_a = {std::move(exact->train), std::move(exact->test)};
    out.delta_total_train = compare_window(out.layer_a.train, out.train, opt.train.total);
    out.delta_total_test = compare_window(out.layer_a.test, out.test, opt.test.total);
    out.jobs_by_path = sim.jobs_by_path.to_map();
    out.final_tier_fraction = std::move(sim.final_tier_fraction);
    out.by_class = std::move(sim.by_class);
  }
  if (!out_path.empty()) {
    if (auto ok = write_artifact(out_path, full); !ok) {
      return fail(ok.error().kind, "write " + out_path.string() + ": " + ok.error().message,
                  ok.error().code);
    }
  }
  return full;
}
}  // namespace tiering::algo
