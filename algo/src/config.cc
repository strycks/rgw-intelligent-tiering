// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/algo/config.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <format>
#include <limits>
#include <map>
#include <nlohmann/json.hpp>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "tiering/algo/trace.h"
#include "tiering/error.h"
#include "tiering/file_io.h"
#include "tiering/policy.h"
#include "tiering/strict_json.h"
#include "tiering/text.h"

namespace tiering::algo {
namespace {

// Matches ^[0-9A-Za-z._-]{1,32}$.
bool is_valid_category_name(std::string_view name) noexcept {
  if (name.empty() || name.size() > 32) {
    return false;
  }
  for (const char ch : name) {
    const bool ok = (ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z') ||
                    (ch >= 'a' && ch <= 'z') || ch == '.' || ch == '_' || ch == '-';
    if (!ok) {
      return false;
    }
  }
  return true;
}

bool is_finite_positive(double v) noexcept { return std::isfinite(v) && v > 0.0; }

Result<std::vector<SizeCategory>> parse_size_categories(
    const std::vector<nlohmann::json>& raw_list) {
  std::vector<SizeCategory> out;
  out.reserve(raw_list.size());
  for (std::size_t i = 0; i < raw_list.size(); ++i) {
    const std::string path = std::format("size_categories[{}]", i);
    if (!raw_list[i].is_object()) {
      return fail(ErrorKind::kInvalid, std::format("field \"{}\" must be an object", path));
    }
    SizeCategory cat;
    JsonFields fields(raw_list[i], path);
    fields.required("name", cat.name).required("size_bytes", cat.size_bytes);
    if (auto ok = fields.finish(); !ok) {
      return std::unexpected(ok.error());
    }
    out.push_back(std::move(cat));
  }
  return out;
}

Result<ObjectiveConfig> parse_objective(const nlohmann::json& obj) {
  ObjectiveConfig out;
  std::vector<nlohmann::json> raw_constraints;
  JsonFields fields(obj, "objective");
  fields.required("minimize", out.minimize).required("constraints", raw_constraints);
  if (auto ok = fields.finish(); !ok) {
    return std::unexpected(ok.error());
  }

  out.constraints.reserve(raw_constraints.size());
  for (std::size_t i = 0; i < raw_constraints.size(); ++i) {
    const std::string path = std::format("objective.constraints[{}]", i);
    if (!raw_constraints[i].is_object()) {
      return fail(ErrorKind::kInvalid, std::format("field \"{}\" must be an object", path));
    }
    ConstraintConfig c;
    std::optional<std::string> tier_from;
    JsonFields cf(raw_constraints[i], path);
    cf.required("metric", c.metric).required("max", c.max);
    if (c.metric == "cold_access_ratio") {
      cf.required("tier_from", tier_from);
    } else {
      cf.optional("tier_from", tier_from);
    }
    if (auto ok = cf.finish(); !ok) {
      return std::unexpected(ok.error());
    }
    if (c.metric == "mean_latency_ms" && tier_from.has_value()) {
      return fail(ErrorKind::kInvalid,
                  std::format("field \"{}.tier_from\" is forbidden for mean_latency_ms", path));
    }
    if (tier_from.has_value()) {
      c.tier_from = std::move(*tier_from);
    }
    out.constraints.push_back(std::move(c));
  }
  return out;
}

Result<ThetaGridConfig> parse_theta_grid(const nlohmann::json& obj) {
  ThetaGridConfig out;
  JsonFields fields(obj, "theta_grid");
  fields.required("min", out.min)
      .required("max", out.max)
      .required("rel_step", out.rel_step)
      .required("max_points", out.max_points)
      .optional("extra", out.extra);
  out.explicit_empty_extra = obj.contains("extra") && out.extra.empty();
  if (auto ok = fields.finish(); !ok) {
    return std::unexpected(ok.error());
  }
  return out;
}

Result<CDConfig> parse_cd(const nlohmann::json& obj) {
  CDConfig out;
  JsonFields fields(obj, "cd");
  fields.required("restarts", out.restarts)
      .required("max_rounds", out.max_rounds)
      .required("seed", out.seed);
  if (auto ok = fields.finish(); !ok) {
    return std::unexpected(ok.error());
  }
  return out;
}

Result<std::string> resolve_path(const std::filesystem::path& base_dir, const std::string& target) {
  if (target.empty()) {
    return std::string{};
  }
  const std::filesystem::path p(target);
  if (p.is_absolute()) {
    return target;
  }
  std::error_code ec;
  const std::filesystem::path abs = std::filesystem::absolute(base_dir / p, ec);
  if (ec) {
    return fail(ErrorKind::kPermanent, std::format("resolve path \"{}\": {}", target, ec.message()),
                ec.value());
  }
  return abs.lexically_normal().string();
}

}  // namespace

Result<void> validate_experiment(const Experiment& exp) {
  if (exp.schema != kExpectedExperimentSchema) {
    return fail(ErrorKind::kInvalid, std::format("field \"schema\" must be \"{}\", got \"{}\"",
                                                 kExpectedExperimentSchema, exp.schema));
  }

  if (exp.trace.empty() && exp.generator_config.empty()) {
    return fail(ErrorKind::kInvalid, "must specify either \"trace\" or \"generator_config\"");
  }
  if (!exp.trace.empty() && !exp.generator_config.empty()) {
    return fail(ErrorKind::kInvalid, "\"trace\" and \"generator_config\" are mutually exclusive");
  }

  if (is_blank(exp.cost)) {
    return fail(ErrorKind::kInvalid, "field \"cost\" cannot be empty");
  }
  if (is_blank(exp.base_policy)) {
    return fail(ErrorKind::kInvalid, "field \"base_policy\" cannot be empty");
  }

  if (exp.size_categories.empty() || exp.size_categories.size() > kMaxSizeCategories) {
    return fail(ErrorKind::kInvalid,
                std::format("field \"size_categories\" must contain 1..{} elements, got {}",
                            kMaxSizeCategories, exp.size_categories.size()));
  }

  std::set<std::string> names_seen;
  std::set<std::int64_t> sizes_seen;
  for (std::size_t i = 0; i < exp.size_categories.size(); ++i) {
    const auto& sc = exp.size_categories[i];
    if (!is_valid_category_name(sc.name)) {
      return fail(ErrorKind::kInvalid,
                  std::format("field \"size_categories[{}].name\" value \"{}\" does not match "
                              "^[0-9A-Za-z._-]{{1,32}}$",
                              i, sc.name));
    }
    if (!names_seen.insert(sc.name).second) {
      return fail(
          ErrorKind::kInvalid,
          std::format("field \"size_categories[{}].name\" value \"{}\" is duplicated", i, sc.name));
    }
    if (sc.size_bytes < 1 || sc.size_bytes > kMaxSizeCategoryBytes) {
      return fail(ErrorKind::kInvalid,
                  std::format("field \"size_categories[{}].size_bytes\" value {} must be in "
                              "[1, {}]",
                              i, sc.size_bytes, kMaxSizeCategoryBytes));
    }
    if (!sizes_seen.insert(sc.size_bytes).second) {
      return fail(ErrorKind::kInvalid,
                  std::format("field \"size_categories[{}].size_bytes\" value {} is duplicated", i,
                              sc.size_bytes));
    }
  }

  if (exp.warmup_days < 0) {
    return fail(ErrorKind::kInvalid,
                std::format("field \"warmup_days\" must be >= 0, got {}", exp.warmup_days));
  }

  if (exp.train_fraction.has_value() && exp.split_day.has_value()) {
    return fail(ErrorKind::kInvalid, "\"train_fraction\" and \"split_day\" are mutually exclusive");
  }
  if (!exp.train_fraction.has_value() && !exp.split_day.has_value()) {
    return fail(ErrorKind::kInvalid, "must specify either \"train_fraction\" or \"split_day\"");
  }
  if (exp.train_fraction.has_value()) {
    const double tf = *exp.train_fraction;
    if (!std::isfinite(tf) || tf <= 0.0 || tf >= 1.0) {
      return fail(ErrorKind::kInvalid,
                  std::format("field \"train_fraction\" must be in (0, 1), got {}", tf));
    }
  }
  if (exp.split_day.has_value() && *exp.split_day < 0) {
    return fail(ErrorKind::kInvalid,
                std::format("field \"split_day\" cannot be negative, got {}", *exp.split_day));
  }

  if (exp.objective.minimize != "total_cost") {
    return fail(ErrorKind::kInvalid,
                std::format("field \"objective.minimize\" must be \"total_cost\", got \"{}\"",
                            exp.objective.minimize));
  }
  for (std::size_t i = 0; i < exp.objective.constraints.size(); ++i) {
    const auto& c = exp.objective.constraints[i];
    if (c.metric != "cold_access_ratio" && c.metric != "mean_latency_ms") {
      return fail(ErrorKind::kInvalid,
                  std::format("field \"objective.constraints[{}].metric\" must be "
                              "\"cold_access_ratio\" or \"mean_latency_ms\", got \"{}\"",
                              i, c.metric));
    }
    if (!is_finite_positive(c.max)) {
      return fail(ErrorKind::kInvalid,
                  std::format("field \"objective.constraints[{}].max\" must be finite > 0, got {}",
                              i, c.max));
    }
    if (c.metric == "cold_access_ratio" && is_blank(c.tier_from)) {
      return fail(ErrorKind::kInvalid,
                  std::format("field \"objective.constraints[{}].tier_from\" is required for "
                              "cold_access_ratio",
                              i));
    }
    if (c.metric == "mean_latency_ms" && !c.tier_from.empty()) {
      return fail(ErrorKind::kInvalid,
                  std::format("field \"objective.constraints[{}].tier_from\" is forbidden for "
                              "mean_latency_ms",
                              i));
    }
  }

  if (exp.alpha_grid.empty()) {
    return fail(ErrorKind::kInvalid, "field \"alpha_grid\" cannot be empty");
  }
  for (std::size_t i = 0; i < exp.alpha_grid.size(); ++i) {
    const double a = exp.alpha_grid[i];
    if (!std::isfinite(a) || a <= 0.0 || a >= 1.0) {
      return fail(ErrorKind::kInvalid,
                  std::format("field \"alpha_grid[{}]\" must be in (0, 1), got {}", i, a));
    }
  }

  if (exp.refine_rounds < 0) {
    return fail(ErrorKind::kInvalid,
                std::format("field \"refine_rounds\" must be >= 0, got {}", exp.refine_rounds));
  }
  if (exp.refine_top < 1) {
    return fail(ErrorKind::kInvalid,
                std::format("field \"refine_top\" must be >= 1, got {}", exp.refine_top));
  }
  if (exp.refine_points < 1) {
    return fail(ErrorKind::kInvalid,
                std::format("field \"refine_points\" must be >= 1, got {}", exp.refine_points));
  }

  const auto& tg = exp.theta_grid;
  if (!is_finite_positive(tg.min)) {
    return fail(ErrorKind::kInvalid,
                std::format("field \"theta_grid.min\" must be finite > 0, got {}", tg.min));
  }
  if (!std::isfinite(tg.max) || tg.max <= tg.min) {
    return fail(ErrorKind::kInvalid,
                std::format("field \"theta_grid.max\" must be finite > min, got {}", tg.max));
  }
  if (!is_finite_positive(tg.rel_step)) {
    return fail(
        ErrorKind::kInvalid,
        std::format("field \"theta_grid.rel_step\" must be finite > 0, got {}", tg.rel_step));
  }
  if (tg.max_points < 2) {
    return fail(ErrorKind::kInvalid,
                std::format("field \"theta_grid.max_points\" must be >= 2, got {}", tg.max_points));
  }
  for (std::size_t i = 0; i < tg.extra.size(); ++i) {
    if (!is_finite_positive(tg.extra[i])) {
      return fail(
          ErrorKind::kInvalid,
          std::format("field \"theta_grid.extra[{}]\" must be finite > 0, got {}", i, tg.extra[i]));
    }
  }

  if (exp.k_per_alpha < 1) {
    return fail(ErrorKind::kInvalid,
                std::format("field \"k_per_alpha\" must be >= 1, got {}", exp.k_per_alpha));
  }
  if (exp.top_k < 1) {
    return fail(ErrorKind::kInvalid,
                std::format("field \"top_k\" must be >= 1, got {}", exp.top_k));
  }

  if (exp.cd.restarts < 1) {
    return fail(ErrorKind::kInvalid,
                std::format("field \"cd.restarts\" must be >= 1, got {}", exp.cd.restarts));
  }
  if (exp.cd.max_rounds < 1) {
    return fail(ErrorKind::kInvalid,
                std::format("field \"cd.max_rounds\" must be >= 1, got {}", exp.cd.max_rounds));
  }

  if (exp.workers < 1 || exp.workers > kMaxWorkers) {
    return fail(ErrorKind::kInvalid, std::format("field \"workers\" must be in 1..{}, got {}",
                                                 kMaxWorkers, exp.workers));
  }
  if (exp.max_objects < 1) {
    return fail(ErrorKind::kInvalid,
                std::format("field \"max_objects\" must be >= 1, got {}", exp.max_objects));
  }
  if (exp.max_records < 1) {
    return fail(ErrorKind::kInvalid,
                std::format("field \"max_records\" must be >= 1, got {}", exp.max_records));
  }
  return {};
}

Result<Experiment> parse_experiment(std::string_view text, const std::filesystem::path& path) {
  auto doc = parse_strict_json(text);
  if (!doc) {
    return std::unexpected(doc.error());
  }

  Experiment exp;
  std::optional<std::string> trace_opt;
  std::optional<std::string> gen_opt;
  std::vector<nlohmann::json> raw_categories;
  nlohmann::json raw_objective;
  nlohmann::json raw_theta_grid;
  nlohmann::json raw_cd;

  // Check array length before copying or allocating elements.
  if (const auto sc_it = doc->find("size_categories");
      sc_it != doc->end() && sc_it->is_array() && sc_it->size() > kMaxSizeCategories) {
    return fail(ErrorKind::kInvalid,
                std::format("field \"size_categories\" must contain 1..{} elements, got {}",
                            kMaxSizeCategories, sc_it->size()));
  }

  JsonFields fields(*doc);
  fields.required("schema", exp.schema)
      .optional("note", exp.note)
      .optional("trace", trace_opt)
      .optional("generator_config", gen_opt)
      .required("cost", exp.cost)
      .required("base_policy", exp.base_policy)
      .required("size_categories", raw_categories)
      .required("warmup_days", exp.warmup_days)
      .optional("train_fraction", exp.train_fraction)
      .optional("split_day", exp.split_day)
      .required("objective", raw_objective)
      .required("alpha_grid", exp.alpha_grid)
      .required("refine_rounds", exp.refine_rounds)
      .required("refine_top", exp.refine_top)
      .required("refine_points", exp.refine_points)
      .required("theta_grid", raw_theta_grid)
      .required("k_per_alpha", exp.k_per_alpha)
      .required("top_k", exp.top_k)
      .required("cd", raw_cd)
      .required("workers", exp.workers)
      .required("max_objects", exp.max_objects)
      .required("max_records", exp.max_records);
  if (auto ok = fields.finish(); !ok) {
    return std::unexpected(ok.error());
  }

  if (!trace_opt.has_value() && !gen_opt.has_value()) {
    return fail(ErrorKind::kInvalid, "field \"trace\" or \"generator_config\" is missing");
  }
  if (trace_opt.has_value() && gen_opt.has_value()) {
    return fail(ErrorKind::kInvalid, "\"trace\" and \"generator_config\" are mutually exclusive");
  }
  if (trace_opt.has_value()) {
    exp.trace = std::move(*trace_opt);
  }
  if (gen_opt.has_value()) {
    exp.generator_config = std::move(*gen_opt);
  }

  if (!exp.train_fraction.has_value() && !exp.split_day.has_value()) {
    return fail(ErrorKind::kInvalid, "field \"train_fraction\" or \"split_day\" is missing");
  }
  if (exp.train_fraction.has_value() && exp.split_day.has_value()) {
    return fail(ErrorKind::kInvalid, "\"train_fraction\" and \"split_day\" are mutually exclusive");
  }

  auto categories = parse_size_categories(raw_categories);
  if (!categories) {
    return std::unexpected(categories.error());
  }
  exp.size_categories = std::move(*categories);

  auto objective = parse_objective(raw_objective);
  if (!objective) {
    return std::unexpected(objective.error());
  }
  exp.objective = std::move(*objective);

  auto theta_grid = parse_theta_grid(raw_theta_grid);
  if (!theta_grid) {
    return std::unexpected(theta_grid.error());
  }
  exp.theta_grid = std::move(*theta_grid);

  auto cd = parse_cd(raw_cd);
  if (!cd) {
    return std::unexpected(cd.error());
  }
  exp.cd = *cd;

  if (auto ok = validate_experiment(exp); !ok) {
    return std::unexpected(ok.error());
  }

  std::error_code ec;
  const std::filesystem::path abs_path = std::filesystem::absolute(path, ec);
  if (ec) {
    return fail(ErrorKind::kPermanent,
                std::format("resolve experiment path \"{}\": {}", path.string(), ec.message()),
                ec.value());
  }
  const std::filesystem::path base_dir = abs_path.lexically_normal().parent_path();
  exp.dir = base_dir.string();

  auto res_trace = resolve_path(base_dir, exp.trace);
  if (!res_trace) {
    return std::unexpected(res_trace.error());
  }
  exp.resolved_trace = std::move(*res_trace);

  auto res_gen = resolve_path(base_dir, exp.generator_config);
  if (!res_gen) {
    return std::unexpected(res_gen.error());
  }
  exp.resolved_gen_config = std::move(*res_gen);

  auto res_cost = resolve_path(base_dir, exp.cost);
  if (!res_cost) {
    return std::unexpected(res_cost.error());
  }
  exp.resolved_cost = std::move(*res_cost);

  auto res_pol = resolve_path(base_dir, exp.base_policy);
  if (!res_pol) {
    return std::unexpected(res_pol.error());
  }
  exp.resolved_base_policy = std::move(*res_pol);

  return exp;
}

Result<Experiment> load_experiment(const std::filesystem::path& path) {
  auto text = read_file(path);
  if (!text) {
    return fail(text.error().kind,
                std::format("failed to read experiment file \"{}\": {}", path.string(),
                            text.error().message),
                text.error().code);
  }
  return parse_experiment(*text, path);
}

Result<Windows> compute_windows(const Experiment& exp, const TraceMeta& meta) {
  const std::int64_t end = meta.n_days;
  const std::int64_t train_start = exp.warmup_days;

  if (exp.split_day.has_value() && exp.train_fraction.has_value()) {
    return fail(ErrorKind::kInvalid, "\"train_fraction\" and \"split_day\" are mutually exclusive");
  }

  std::int64_t split = 0;
  if (exp.split_day.has_value()) {
    split = *exp.split_day;
  } else if (exp.train_fraction.has_value()) {
    if (train_start < 0 || end < train_start) {
      return fail(ErrorKind::kInvalid,
                  std::format("invalid windows: 0 <= train_start={} < end={} not satisfied",
                              train_start, end));
    }
    const double floored =
        std::floor(static_cast<double>(end - train_start) * (*exp.train_fraction));
    if (!std::isfinite(floored) ||
        floored < static_cast<double>(std::numeric_limits<std::int64_t>::min()) ||
        floored >= 9223372036854775808.0) {
      return fail(ErrorKind::kInvalid,
                  "invalid windows: \"train_fraction\" produces out-of-range split");
    }
    const auto offset = static_cast<std::int64_t>(floored);
    if ((offset > 0 && train_start > std::numeric_limits<std::int64_t>::max() - offset) ||
        (offset < 0 && train_start < std::numeric_limits<std::int64_t>::min() - offset)) {
      return fail(ErrorKind::kInvalid, "invalid windows: split overflows int64");
    }
    split = train_start + offset;
  } else {
    return fail(ErrorKind::kInvalid, "must specify either \"train_fraction\" or \"split_day\"");
  }

  if (!(0 <= train_start && train_start < split && split < end)) {
    return fail(ErrorKind::kInvalid,
                std::format("invalid windows: 0 <= train_start={} < split={} < end={} not "
                            "satisfied (warmup_days={}, n_days={})",
                            train_start, split, end, exp.warmup_days, meta.n_days));
  }
  return Windows{.start = 0, .train_start = train_start, .split = split, .end = end};
}

Result<ResolvedObjective> resolve_objective(const Experiment& exp, const Policy& policy) {
  if (exp.objective.minimize != "total_cost") {
    return fail(ErrorKind::kInvalid,
                std::format("field \"objective.minimize\" must be \"total_cost\", got \"{}\"",
                            exp.objective.minimize));
  }

  std::map<std::string, int> tier_map;
  for (std::size_t i = 0; i < policy.tiers.size(); ++i) {
    tier_map[policy.tiers[i].storage_class] = static_cast<int>(i);
  }

  std::vector<ResolvedConstraint> resolved;
  resolved.reserve(exp.objective.constraints.size());
  for (const auto& c : exp.objective.constraints) {
    ResolvedConstraint rc;
    rc.metric = c.metric;
    rc.max = c.max;
    if (c.metric == "cold_access_ratio") {
      const auto it = tier_map.find(c.tier_from);
      if (it == tier_map.end()) {
        return fail(ErrorKind::kInvalid,
                    std::format("constraint cold_access_ratio tier_from \"{}\" not in policy tiers",
                                c.tier_from));
      }
      const int idx = it->second;
      if (idx < 1 || static_cast<std::size_t>(idx) >= policy.tiers.size()) {
        return fail(ErrorKind::kInvalid,
                    std::format("constraint cold_access_ratio tier_from \"{}\" must be in 1..{}, "
                                "got index {}",
                                c.tier_from, policy.tiers.size() - 1, idx));
      }
      rc.tier_from = c.tier_from;
      rc.tier_from_idx = idx;
    } else if (c.metric == "mean_latency_ms") {
      if (!is_blank(c.tier_from)) {
        return fail(ErrorKind::kInvalid, "constraint mean_latency_ms must not have \"tier_from\"");
      }
    }
    resolved.push_back(std::move(rc));
  }

  return ResolvedObjective{.minimize = exp.objective.minimize, .constraints = std::move(resolved)};
}

}  // namespace tiering::algo
