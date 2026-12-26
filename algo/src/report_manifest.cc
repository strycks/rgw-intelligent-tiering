// SPDX-License-Identifier: LGPL-2.1-or-later
#include <expected>
#include <filesystem>
#include <format>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "tiering/algo/artifact.h"
#include "tiering/algo/build_info.h"
#include "tiering/algo/config.h"
#include "tiering/algo/cost.h"
#include "tiering/algo/report.h"
#include "tiering/algo/trace.h"
#include "tiering/error.h"
#include "tiering/go_json.h"
#include "tiering/policy.h"

namespace tiering::algo {
namespace {

Result<std::string> encode_experiment_resolved(const Experiment& exp) {
  GoJson::Array cats;
  cats.reserve(exp.size_categories.size());
  for (const auto& c : exp.size_categories) {
    cats.push_back(GoJson::object({{"name", c.name}, {"size_bytes", c.size_bytes}}));
  }

  GoJson::Array constraints;
  constraints.reserve(exp.objective.constraints.size());
  for (const auto& c : exp.objective.constraints) {
    GoJson::Object obj;
    obj.emplace_back("metric", c.metric);
    if (!c.tier_from.empty()) {
      obj.emplace_back("tier_from", c.tier_from);
    }
    obj.emplace_back("max", c.max);
    constraints.push_back(GoJson::object(std::move(obj)));
  }

  GoJson::Array alpha_grid;
  alpha_grid.reserve(exp.alpha_grid.size());
  for (const double a : exp.alpha_grid) {
    alpha_grid.emplace_back(a);
  }

  GoJson::Object theta_grid;
  theta_grid.emplace_back("min", exp.theta_grid.min);
  theta_grid.emplace_back("max", exp.theta_grid.max);
  theta_grid.emplace_back("rel_step", exp.theta_grid.rel_step);
  theta_grid.emplace_back("max_points", exp.theta_grid.max_points);
  if (!exp.theta_grid.extra.empty()) {
    GoJson::Array extra;
    extra.reserve(exp.theta_grid.extra.size());
    for (const double v : exp.theta_grid.extra) {
      extra.emplace_back(v);
    }
    theta_grid.emplace_back("extra", GoJson::array(std::move(extra)));
  }

  GoJson::Object root;
  root.emplace_back("schema", exp.schema);
  if (!exp.note.empty()) {
    root.emplace_back("note", exp.note);
  }
  if (!exp.trace.empty()) {
    root.emplace_back("trace", exp.trace);
  }
  if (!exp.generator_config.empty()) {
    root.emplace_back("generator_config", exp.generator_config);
  }
  root.emplace_back("cost", exp.cost);
  root.emplace_back("base_policy", exp.base_policy);
  root.emplace_back("size_categories", GoJson::array(std::move(cats)));
  root.emplace_back("warmup_days", exp.warmup_days);
  if (exp.train_fraction.has_value()) {
    root.emplace_back("train_fraction", *exp.train_fraction);
  }
  if (exp.split_day.has_value()) {
    root.emplace_back("split_day", *exp.split_day);
  }
  root.emplace_back("objective",
                    GoJson::object({{"minimize", exp.objective.minimize},
                                    {"constraints", GoJson::array(std::move(constraints))}}));
  root.emplace_back("alpha_grid", GoJson::array(std::move(alpha_grid)));
  root.emplace_back("refine_rounds", exp.refine_rounds);
  root.emplace_back("refine_top", exp.refine_top);
  root.emplace_back("refine_points", exp.refine_points);
  root.emplace_back("theta_grid", GoJson::object(std::move(theta_grid)));
  root.emplace_back("k_per_alpha", exp.k_per_alpha);
  root.emplace_back("top_k", exp.top_k);
  root.emplace_back("cd", GoJson::object({{"restarts", exp.cd.restarts},
                                          {"max_rounds", exp.cd.max_rounds},
                                          {"seed", exp.cd.seed}}));
  root.emplace_back("workers", exp.workers);
  root.emplace_back("max_objects", exp.max_objects);
  root.emplace_back("max_records", exp.max_records);

  return go_json_dump(GoJson::object(std::move(root)), /*indent=*/false, /*escape_html=*/true);
}

}  // namespace

Result<ManifestData> generate_manifest(std::string_view run_id,
                                       const std::filesystem::path& exp_path, const Experiment& exp,
                                       const CostModel& cm, const Policy& base_policy,
                                       const std::filesystem::path& trace_meta_path) {
  std::map<std::string, ManifestInputItem> inputs;
  const auto add_input = [&](const std::string& name,
                             const std::filesystem::path& path) -> Result<void> {
    if (path.empty()) {
      return {};
    }
    std::error_code ec;
    const auto abs_path = std::filesystem::absolute(path, ec).lexically_normal();
    if (ec) {
      return fail(ErrorKind::kPermanent,
                  std::format("input {} abs {}: {}", name, path.string(), ec.message()),
                  ec.value());
    }
    const auto hash = file_sha256(abs_path);
    if (!hash) {
      return fail(
          hash.error().kind,
          std::format("input {} hash {}: {}", name, abs_path.string(), hash.error().message),
          hash.error().code);
    }
    inputs.emplace(name, ManifestInputItem{.path = abs_path.string(), .sha256 = *hash});
    return {};
  };

  if (auto ok = add_input("experiment", exp_path); !ok) {
    return std::unexpected(ok.error());
  }
  if (auto ok = add_input("cost", exp.resolved_cost); !ok) {
    return std::unexpected(ok.error());
  }
  if (auto ok = add_input("base_policy", exp.resolved_base_policy); !ok) {
    return std::unexpected(ok.error());
  }
  if (!exp.resolved_gen_config.empty()) {
    if (auto ok = add_input("generator_config", exp.resolved_gen_config); !ok) {
      return std::unexpected(ok.error());
    }
  }
  if (auto ok = add_input("trace", exp.resolved_trace); !ok) {
    return std::unexpected(ok.error());
  }
  if (!trace_meta_path.empty()) {
    if (auto ok = add_input("trace_meta", trace_meta_path); !ok) {
      return std::unexpected(ok.error());
    }
  }

  Experiment resolved_exp = exp;
  if (!resolved_exp.trace.empty()) {
    resolved_exp.trace = exp.resolved_trace;
  }
  if (!resolved_exp.generator_config.empty()) {
    resolved_exp.generator_config = exp.resolved_gen_config;
  }
  resolved_exp.cost = exp.resolved_cost;
  resolved_exp.base_policy = exp.resolved_base_policy;

  const auto resolved_json = encode_experiment_resolved(resolved_exp);
  if (!resolved_json) {
    return fail(resolved_json.error().kind,
                std::format("marshal experiment_resolved: {}", resolved_json.error().message),
                resolved_json.error().code);
  }

  std::vector<std::string> tiers;
  tiers.reserve(base_policy.tiers.size());
  for (const auto& t : base_policy.tiers) {
    tiers.push_back(t.storage_class);
  }

  return ManifestData{
      .schema = std::string(kSchemaManifestV4),
      .run_id = std::string(run_id),
      .simulator_revision = std::string(build_info::kSimulatorRevision),
      .vcs_modified = build_info::kVcsModified,
      .compiler = std::string(build_info::kCompiler),
      .tiers = std::move(tiers),
      .base_defer_days = base_policy.defer_days,
      .base_max_eval_horizon_days = base_policy.max_eval_horizon_days,
      .experiment_resolved = *resolved_json,
      .inputs = std::move(inputs),
      .cost_source = cm.source,
      .cost_unit = cm.unit,
      .cost_unit_note = cm.unit_note,
      .cost_example = cm.example,
  };
}

}  // namespace tiering::algo
