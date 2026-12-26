// SPDX-License-Identifier: LGPL-2.1-or-later
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <format>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "artifact_codec.h"
#include "tiering/algo/artifact.h"
#include "tiering/algo/config.h"
#include "tiering/error.h"

namespace tiering::algo {
namespace artifact_detail {

Result<void> validate_category(const Category& category, std::string_view prefix) {
  if (category.size_bytes < 1) {
    return fail(ErrorKind::kInvalid,
                std::format("{}.size_bytes must be >= 1, got {}", prefix, category.size_bytes));
  }
  if (category.name.empty()) {
    return fail(ErrorKind::kInvalid, std::format("{}.name cannot be empty", prefix));
  }
  return {};
}

Result<std::size_t> validate_tiers_and_initial(const std::vector<std::string>& tiers,
                                               std::string_view initial_tier,
                                               std::string_view prefix) {
  const std::size_t t = tiers.size();
  if (t < 2) {
    return fail(ErrorKind::kInvalid,
                std::format("{}.tiers must have >= 2 elements, got {}", prefix, t));
  }
  std::set<std::string, std::less<>> seen;
  for (std::size_t i = 0; i < t; ++i) {
    if (tiers[i].empty()) {
      return fail(ErrorKind::kInvalid, std::format("{}.tiers[{}] cannot be empty", prefix, i));
    }
    if (!seen.insert(tiers[i]).second) {
      return fail(ErrorKind::kInvalid,
                  std::format("{}.tiers has duplicate element \"{}\"", prefix, tiers[i]));
    }
  }
  if (initial_tier != tiers[0]) {
    return fail(ErrorKind::kInvalid,
                std::format("{}.initial_tier \"{}\" must equal tiers[0] \"{}\"", prefix,
                            initial_tier, tiers[0]));
  }
  return t;
}

Result<void> validate_windows(const OPTWindows& windows, std::string_view prefix) {
  if (!(windows.train_start < windows.split && windows.split < windows.end)) {
    return fail(ErrorKind::kInvalid,
                std::format("{}: train_start={} < split={} < end={} not satisfied", prefix,
                            windows.train_start, windows.split, windows.end));
  }
  return {};
}

namespace {

Result<void> validate_theta(const std::vector<double>& theta, std::size_t tier_count,
                            std::string_view prefix) {
  if (theta.size() != tier_count - 1) {
    const std::string msg =
        std::format("{}.theta length {} != T-1 ({})", prefix, theta.size(), tier_count - 1);
    return fail(ErrorKind::kInvalid, msg);
  }
  for (std::size_t j = 0; j < theta.size(); ++j) {
    const double th = theta[j];
    if (th <= 0.0 || !std::isfinite(th)) {
      const std::string msg =
          std::format("{}.theta[{}] must be > 0 and finite, got {}", prefix, j, th);
      return fail(ErrorKind::kInvalid, msg);
    }
    if (j > 0 && th >= theta[j - 1]) {
      const std::string msg = std::format("{}.theta not strictly decreasing at {}", prefix, j);
      return fail(ErrorKind::kInvalid, msg);
    }
  }
  return {};
}

}  // namespace

Result<void> validate_candidate_a(const CandidateA& candidate, std::size_t tier_count,
                                  std::string_view prefix) {
  if (candidate.min_object_size_bytes != 0) {
    const std::string msg = std::format("{}.min_object_size_bytes: must be 0 for layer A, got {}",
                                        prefix, candidate.min_object_size_bytes);
    return fail(ErrorKind::kInvalid, msg);
  }
  const std::string expected_id =
      format_candidate_id(candidate.alpha, candidate.theta, candidate.min_object_size_bytes);
  if (candidate.id != expected_id) {
    const std::string msg =
        std::format("{}.id \"{}\" does not match format \"{}\"", prefix, candidate.id, expected_id);
    return fail(ErrorKind::kInvalid, msg);
  }
  if (auto ok = validate_theta(candidate.theta, tier_count, prefix); !ok) {
    return ok;
  }
  if (auto ok = validate_window_metrics(candidate.train, tier_count, MetricsLayer::kA,
                                        std::format("{}.train", prefix));
      !ok) {
    return ok;
  }
  return validate_window_metrics(candidate.test, tier_count, MetricsLayer::kA,
                                 std::format("{}.test", prefix));
}

Result<void> validate_candidate_b(const CandidateB& candidate, std::size_t tier_count,
                                  std::string_view prefix) {
  const std::string expected_id =
      format_candidate_id(candidate.alpha, candidate.theta, candidate.min_object_size_bytes);
  if (candidate.id != expected_id) {
    const std::string msg =
        std::format("{}.id \"{}\" does not match format \"{}\"", prefix, candidate.id, expected_id);
    return fail(ErrorKind::kInvalid, msg);
  }
  if (auto ok = validate_theta(candidate.theta, tier_count, prefix); !ok) {
    return ok;
  }
  if (auto ok = validate_window_metrics(candidate.train, tier_count, MetricsLayer::kB,
                                        std::format("{}.train", prefix));
      !ok) {
    return ok;
  }
  if (auto ok = validate_window_metrics(candidate.test, tier_count, MetricsLayer::kB,
                                        std::format("{}.test", prefix));
      !ok) {
    return ok;
  }
  if (auto ok = validate_window_metrics(candidate.layer_a.train, tier_count, MetricsLayer::kA,
                                        std::format("{}.layer_a.train", prefix));
      !ok) {
    return ok;
  }
  if (auto ok = validate_window_metrics(candidate.layer_a.test, tier_count, MetricsLayer::kA,
                                        std::format("{}.layer_a.test", prefix));
      !ok) {
    return ok;
  }
  for (const auto& [cls, cw] : candidate.by_class) {
    if (auto ok = validate_window_metrics(cw.train, tier_count, MetricsLayer::kB,
                                          std::format("{}.by_class[{}].train", prefix, cls));
        !ok) {
      return ok;
    }
    if (auto ok = validate_window_metrics(cw.test, tier_count, MetricsLayer::kB,
                                          std::format("{}.by_class[{}].test", prefix, cls));
        !ok) {
      return ok;
    }
  }
  return {};
}

namespace {

Result<void> validate_recency_window_metrics(const WindowMetrics& w, std::size_t tier_count,
                                             std::string_view path) {
  if (w.cold_access_ratio.size() != tier_count - 1) {
    const std::string msg = std::format("{}.cold_access_ratio: length {} != T-1 ({})", path,
                                        w.cold_access_ratio.size(), tier_count - 1);
    return fail(ErrorKind::kInvalid, msg);
  }
  if (w.tier_fraction.has_value()) {
    return fail(ErrorKind::kInvalid,
                std::format("{}.tier_fraction: must be null for recency", path));
  }
  if (w.eval != 0.0) {
    return fail(ErrorKind::kInvalid,
                std::format("{}.eval: must be 0 for recency, got {}", path, w.eval));
  }
  if (w.eval_jobs != 0) {
    return fail(ErrorKind::kInvalid,
                std::format("{}.eval_jobs: must be 0 for recency, got {}", path, w.eval_jobs));
  }
  return {};
}

}  // namespace
}  // namespace artifact_detail

Result<void> validate_window_metrics(const WindowMetrics& metrics, std::size_t tier_count,
                                     MetricsLayer layer, std::string_view path) {
  if (metrics.cold_access_ratio.size() != tier_count - 1) {
    return fail(ErrorKind::kInvalid,
                std::format("{}.cold_access_ratio: length {} != T-1 ({})", path,
                            metrics.cold_access_ratio.size(), tier_count - 1));
  }
  if (layer == MetricsLayer::kA) {
    const std::size_t len = metrics.tier_fraction ? metrics.tier_fraction->size() : 0;
    if (!metrics.tier_fraction.has_value() || len != tier_count) {
      return fail(ErrorKind::kInvalid,
                  std::format("{}.tier_fraction: length {} != T ({})", path, len, tier_count));
    }
  } else {
    if (metrics.tier_fraction.has_value()) {
      return fail(ErrorKind::kInvalid,
                  std::format("{}.tier_fraction: must be null for layer B", path));
    }
  }
  return {};
}

namespace {

Result<std::size_t> validate_common_header(std::string_view schema,
                                           std::string_view expected_schema,
                                           const Category& category,
                                           const std::vector<std::string>& tiers,
                                           std::string_view initial_tier,
                                           const OPTWindows& windows) {
  if (schema != expected_schema) {
    const std::string msg =
        std::format("schema mismatch: got \"{}\", expected \"{}\"", schema, expected_schema);
    return fail(ErrorKind::kInvalid, msg);
  }
  if (auto ok = artifact_detail::validate_category(category, "category"); !ok) {
    return std::unexpected(ok.error());
  }
  const auto tier_count = artifact_detail::validate_tiers_and_initial(tiers, initial_tier, "root");
  if (!tier_count) {
    return std::unexpected(tier_count.error());
  }
  if (auto ok = artifact_detail::validate_windows(windows, "windows"); !ok) {
    return std::unexpected(ok.error());
  }
  return *tier_count;
}

}  // namespace

Result<void> validate_artifact(const OPTData& data) {
  const auto tier_count = validate_common_header(data.schema, kSchemaOptV3, data.category,
                                                 data.tiers, data.initial_tier, data.windows);
  if (!tier_count) {
    return std::unexpected(tier_count.error());
  }
  return {};
}

Result<void> validate_artifact(const RecencyData& data) {
  const auto tier_count = validate_common_header(data.schema, kSchemaRecencyV1, data.category,
                                                 data.tiers, data.initial_tier, data.windows);
  if (!tier_count) {
    return std::unexpected(tier_count.error());
  }
  if (data.idle_days.size() != *tier_count - 1) {
    return fail(ErrorKind::kInvalid, std::format("idle_days length {} != T-1 ({})",
                                                 data.idle_days.size(), *tier_count - 1));
  }
  for (std::size_t i = 0; i < data.idle_days.size(); ++i) {
    const std::int64_t d = data.idle_days[i];
    if (d < 2 || d > 36500) {
      return fail(ErrorKind::kInvalid,
                  std::format("idle_days[{}] = {} out of valid range [2, 36500]", i, d));
    }
    if (i > 0 && d <= data.idle_days[i - 1]) {
      return fail(ErrorKind::kInvalid,
                  std::format("idle_days not strictly increasing at index {}: {} <= {}", i, d,
                              data.idle_days[i - 1]));
    }
  }
  if (data.min_object_size_bytes < 0) {
    return fail(ErrorKind::kInvalid, std::format("min_object_size_bytes cannot be negative ({})",
                                                 data.min_object_size_bytes));
  }
  if (data.final_tier_fraction.size() != *tier_count) {
    return fail(ErrorKind::kInvalid, std::format("final_tier_fraction length {} != T ({})",
                                                 data.final_tier_fraction.size(), *tier_count));
  }
  if (auto ok = artifact_detail::validate_recency_window_metrics(data.train, *tier_count, "train");
      !ok) {
    return ok;
  }
  if (auto ok = artifact_detail::validate_recency_window_metrics(data.test, *tier_count, "test");
      !ok) {
    return ok;
  }
  for (const auto& [cls, cw] : data.by_class) {
    if (auto ok = artifact_detail::validate_recency_window_metrics(
            cw.train, *tier_count, std::format("by_class[{}].train", cls));
        !ok) {
      return ok;
    }
    if (auto ok = artifact_detail::validate_recency_window_metrics(
            cw.test, *tier_count, std::format("by_class[{}].test", cls));
        !ok) {
      return ok;
    }
  }
  return {};
}

Result<void> validate_artifact(const SweepData& data) {
  const auto tier_count = validate_common_header(data.schema, kSchemaSweepV3, data.category,
                                                 data.tiers, data.initial_tier, data.windows);
  if (!tier_count) {
    return std::unexpected(tier_count.error());
  }
  for (std::size_t i = 0; i < data.alphas.size(); ++i) {
    const std::string prefix = std::format("alphas[{}]", i);
    const auto& a = data.alphas[i];
    if (auto ok = artifact_detail::validate_candidate_a(
            a.best_unconstrained, *tier_count, std::format("{}.best_unconstrained", prefix));
        !ok) {
      return ok;
    }
    for (std::size_t k = 0; k < a.kept.size(); ++k) {
      if (auto ok = artifact_detail::validate_candidate_a(a.kept[k], *tier_count,
                                                          std::format("{}.kept[{}]", prefix, k));
          !ok) {
        return ok;
      }
    }
  }
  for (std::size_t i = 0; i < data.top_k.size(); ++i) {
    if (auto ok = artifact_detail::validate_candidate_a(data.top_k[i], *tier_count,
                                                        std::format("top_k[{}]", i));
        !ok) {
      return ok;
    }
  }
  return {};
}

Result<void> validate_artifact(const FullData& data) {
  const auto tier_count = validate_common_header(data.schema, kSchemaFullV3, data.category,
                                                 data.tiers, data.initial_tier, data.windows);
  if (!tier_count) {
    return std::unexpected(tier_count.error());
  }
  for (std::size_t i = 0; i < data.candidates.size(); ++i) {
    const auto& c = data.candidates[i];
    const std::string prefix = std::format("candidates[{}]({})", i, c.id);
    if (auto ok = artifact_detail::validate_candidate_b(c, *tier_count, prefix); !ok) {
      return ok;
    }
  }
  return {};
}

namespace {

// Exact two's-complement 128-bit accumulator without compiler extensions so map sums are
// order-independent and never overflow silently.
struct ExactSum {
  std::uint64_t lo = 0;
  std::int64_t hi = 0;

  void add(std::int64_t v) noexcept {
    const auto uv = static_cast<std::uint64_t>(v);
    const std::uint64_t next = lo + uv;
    if (v >= 0) {
      if (next < lo) {
        ++hi;
      }
    } else if (next > lo) {
      --hi;
    }
    lo = next;
  }

  bool fits_i64() const noexcept {
    const std::int64_t sign_ext = (lo >> 63U) != 0U ? -1 : 0;
    return hi == sign_ext;
  }

  std::int64_t as_i64() const noexcept { return static_cast<std::int64_t>(lo); }

  bool equals(std::int64_t target) const noexcept { return fits_i64() && as_i64() == target; }
};

Result<void> check_sum_matches(const ExactSum& sum, std::string_view sum_label,
                               std::string_view target_label, std::int64_t target) {
  if (sum.equals(target)) {
    return {};
  }
  if (!sum.fits_i64()) {
    const std::string msg =
        std::format("{} overflows int64 != {}={}", sum_label, target_label, target);
    return fail(ErrorKind::kInvalid, msg);
  }
  const std::string msg =
      std::format("{}={} != {}={}", sum_label, sum.as_i64(), target_label, target);
  return fail(ErrorKind::kInvalid, msg);
}

ExactSum sum_map_values(const std::map<std::string, std::int64_t>& counts) noexcept {
  ExactSum sum;
  for (const auto& [key, val] : counts) {
    (void)key;
    sum.add(val);
  }
  return sum;
}

}  // namespace

Result<void> validate_artifact(const ProposalData& data) {
  if (data.schema != kSchemaProposalV2) {
    const std::string msg =
        std::format("schema mismatch: got \"{}\", expected \"{}\"", data.schema, kSchemaProposalV2);
    return fail(ErrorKind::kInvalid, msg);
  }
  if (auto ok = artifact_detail::validate_category(data.category, "category"); !ok) {
    return ok;
  }
  if (data.status != "FEASIBLE" && data.status != "NO_FEASIBLE_CANDIDATE") {
    const std::string msg =
        std::format("status must be FEASIBLE or NO_FEASIBLE_CANDIDATE, got \"{}\"", data.status);
    return fail(ErrorKind::kInvalid, msg);
  }
  if (data.status == "FEASIBLE") {
    if (!data.chosen_id.has_value() || !data.chosen.has_value()) {
      return fail(ErrorKind::kInvalid,
                  "chosen_id and chosen must be non-null when status is FEASIBLE");
    }
    if (data.chosen->id != *data.chosen_id) {
      const std::string msg =
          std::format("chosen.id \"{}\" != chosen_id \"{}\"", data.chosen->id, *data.chosen_id);
      return fail(ErrorKind::kInvalid, msg);
    }
    const std::size_t tier_count = data.chosen->theta.size() + 1;
    if (auto ok = artifact_detail::validate_candidate_b(*data.chosen, tier_count, "chosen"); !ok) {
      return ok;
    }
  } else if (data.chosen_id.has_value() || data.chosen.has_value() || data.chosen_gap.has_value()) {
    return fail(ErrorKind::kInvalid,
                "chosen fields must be null when status is NO_FEASIBLE_CANDIDATE");
  }
  return {};
}

Result<void> validate_artifact(const PaybackData& data) {
  if (data.schema != kSchemaPaybackV2) {
    const std::string msg =
        std::format("schema mismatch: got \"{}\", expected \"{}\"", data.schema, kSchemaPaybackV2);
    return fail(ErrorKind::kInvalid, msg);
  }
  for (std::size_t i = 0; i < data.rows.size(); ++i) {
    const auto& r = data.rows[i];
    const std::string prefix = std::format("rows[{}]", i);
    if (r.category.empty()) {
      return fail(ErrorKind::kInvalid, std::format("{}.category cannot be empty", prefix));
    }
    if (r.size_bytes < 1) {
      const std::string msg =
          std::format("{}.size_bytes must be >= 1, got {}", prefix, r.size_bytes);
      return fail(ErrorKind::kInvalid, msg);
    }
    if (r.from.empty() || r.to.empty() || r.from == r.to) {
      const std::string msg =
          std::format("{}: invalid transition pair from=\"{}\" to=\"{}\"", prefix, r.from, r.to);
      return fail(ErrorKind::kInvalid, msg);
    }
  }
  return {};
}

Result<void> validate_artifact(const TraceSummaryData& data) {
  if (data.schema != kSchemaTraceSummaryV2) {
    const std::string msg = std::format("schema mismatch: got \"{}\", expected \"{}\"", data.schema,
                                        kSchemaTraceSummaryV2);
    return fail(ErrorKind::kInvalid, msg);
  }
  if (data.n_objects < 1) {
    const std::string msg = std::format("n_objects must be >= 1, got {}", data.n_objects);
    return fail(ErrorKind::kInvalid, msg);
  }
  if (data.n_days < 1) {
    return fail(ErrorKind::kInvalid, std::format("n_days must be >= 1, got {}", data.n_days));
  }
  if (auto ok = artifact_detail::validate_windows(data.windows, "windows"); !ok) {
    return ok;
  }
  if (auto ok = check_sum_matches(sum_map_values(data.class_counts), "sum(class_counts)",
                                  "n_objects", data.n_objects);
      !ok) {
    return ok;
  }
  if (auto ok = check_sum_matches(sum_map_values(data.accesses_by_class), "sum(accesses_by_class)",
                                  "total_accesses", data.total_accesses);
      !ok) {
    return ok;
  }
  ExactSum win_sum;
  win_sum.add(data.accesses_by_window.warmup);
  win_sum.add(data.accesses_by_window.train);
  win_sum.add(data.accesses_by_window.test);
  return check_sum_matches(win_sum, "warmup+train+test", "total_accesses", data.total_accesses);
}

Result<Experiment> resolved_experiment(const ManifestData& data) {
  auto exp = parse_experiment(data.experiment_resolved, "manifest.json");
  if (!exp) {
    return fail(exp.error().kind, std::format("experiment_resolved: {}", exp.error().message),
                exp.error().code);
  }
  const auto check_abs = [](std::string_view field, const std::string& p) -> Result<void> {
    if (!p.empty() && !std::filesystem::path(p).is_absolute()) {
      return fail(ErrorKind::kInvalid,
                  std::format("experiment_resolved.{}: path not absolute: {}", field, p));
    }
    return {};
  };
  if (auto ok = check_abs("trace", exp->trace); !ok) {
    return std::unexpected(ok.error());
  }
  if (auto ok = check_abs("generator_config", exp->generator_config); !ok) {
    return std::unexpected(ok.error());
  }
  if (auto ok = check_abs("cost", exp->cost); !ok) {
    return std::unexpected(ok.error());
  }
  if (auto ok = check_abs("base_policy", exp->base_policy); !ok) {
    return std::unexpected(ok.error());
  }
  return exp;
}

Result<void> validate_artifact(const ManifestData& data) {
  if (data.schema != kSchemaManifestV4) {
    const std::string msg =
        std::format("schema mismatch: got \"{}\", expected \"{}\"", data.schema, kSchemaManifestV4);
    return fail(ErrorKind::kInvalid, msg);
  }
  if (data.tiers.size() < 2) {
    return fail(ErrorKind::kInvalid,
                std::format("tiers must have >= 2 elements, got {}", data.tiers.size()));
  }
  for (const std::string_view req : {"experiment", "cost", "base_policy", "trace", "trace_meta"}) {
    if (!data.inputs.contains(std::string(req))) {
      return fail(ErrorKind::kInvalid, std::format("inputs[\"{}\"]: missing required input", req));
    }
  }
  if (auto exp = resolved_experiment(data); !exp) {
    return std::unexpected(exp.error());
  }
  return {};
}

}  // namespace tiering::algo
