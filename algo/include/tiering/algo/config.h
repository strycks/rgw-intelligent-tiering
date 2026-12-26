// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "tiering/algo/trace.h"
#include "tiering/error.h"
#include "tiering/policy.h"

namespace tiering::algo {

inline constexpr std::string_view kExpectedExperimentSchema = "rgw-tiering-algo/experiment/v3";
inline constexpr std::int64_t kMaxSizeCategoryBytes = std::int64_t{1} << 53;
inline constexpr std::size_t kMaxSizeCategories = 16;
inline constexpr std::int64_t kMaxWorkers = 64;

struct SizeCategory {
  std::string name;
  std::int64_t size_bytes = 0;

  bool operator==(const SizeCategory&) const = default;
};

struct ConstraintConfig {
  std::string metric;
  std::string tier_from;
  double max = 0.0;

  bool operator==(const ConstraintConfig&) const = default;
};

struct ObjectiveConfig {
  std::string minimize;
  std::vector<ConstraintConfig> constraints;

  bool operator==(const ObjectiveConfig&) const = default;
};

struct ThetaGridConfig {
  double min = 0.0;
  double max = 0.0;
  double rel_step = 0.0;
  std::int64_t max_points = 0;
  std::vector<double> extra;
  // The sweep artifact distinguishes an explicit [] from an omitted field.
  bool explicit_empty_extra = false;

  bool operator==(const ThetaGridConfig&) const = default;
};

struct CDConfig {
  std::int64_t restarts = 0;
  std::int64_t max_rounds = 0;
  std::uint64_t seed = 0;

  bool operator==(const CDConfig&) const = default;
};

struct Experiment {
  std::string schema;
  std::string note;
  std::string trace;
  std::string generator_config;
  std::string cost;
  std::string base_policy;
  std::vector<SizeCategory> size_categories;
  std::int64_t warmup_days = 0;
  std::optional<double> train_fraction;
  std::optional<std::int64_t> split_day;
  ObjectiveConfig objective;
  std::vector<double> alpha_grid;
  std::int64_t refine_rounds = 0;
  std::int64_t refine_top = 0;
  std::int64_t refine_points = 0;
  ThetaGridConfig theta_grid;
  std::int64_t k_per_alpha = 0;
  std::int64_t top_k = 0;
  CDConfig cd;
  std::int64_t workers = 0;
  std::int64_t max_objects = 0;
  std::int64_t max_records = 0;

  // Absolute paths resolved against the experiment file directory.
  std::string dir;
  std::string resolved_trace;
  std::string resolved_gen_config;
  std::string resolved_cost;
  std::string resolved_base_policy;
};

struct Windows {
  std::int64_t start = 0;
  std::int64_t train_start = 0;
  std::int64_t split = 0;
  std::int64_t end = 0;

  bool operator==(const Windows&) const = default;
};

struct ResolvedConstraint {
  std::string metric;
  std::string tier_from;
  int tier_from_idx = 0;
  double max = 0.0;

  bool operator==(const ResolvedConstraint&) const = default;
};

struct ResolvedObjective {
  std::string minimize;
  std::vector<ResolvedConstraint> constraints;

  bool operator==(const ResolvedObjective&) const = default;
};

// Validates semantic constraints of an Experiment specification.
Result<void> validate_experiment(const Experiment& exp);

// Strictly parses and validates an experiment/v3 JSON document and resolves relative paths against
// `path`'s parent directory.
Result<Experiment> parse_experiment(std::string_view text, const std::filesystem::path& path);

// Reads, parses and validates an experiment/v3 JSON file from disk.
Result<Experiment> load_experiment(const std::filesystem::path& path);

// Computes window boundaries enforcing 0 <= train_start < split < end.
Result<Windows> compute_windows(const Experiment& exp, const TraceMeta& meta);

// Validates and resolves objective constraints against the base policy's tiers.
Result<ResolvedObjective> resolve_objective(const Experiment& exp, const Policy& policy);

}  // namespace tiering::algo
