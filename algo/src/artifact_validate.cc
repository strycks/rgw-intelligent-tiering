// SPDX-License-Identifier: LGPL-2.1-or-later
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <format>
#include <functional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "artifact_codec.h"
#include "tiering/algo/artifact.h"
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

Result<void> validate_artifact(const OPTData& data) {
  if (data.schema != kSchemaOptV3) {
    return fail(ErrorKind::kInvalid, std::format("schema mismatch: got \"{}\", expected \"{}\"",
                                                 data.schema, kSchemaOptV3));
  }
  if (auto ok = artifact_detail::validate_category(data.category, "category"); !ok) {
    return ok;
  }
  if (auto ok = artifact_detail::validate_tiers_and_initial(data.tiers, data.initial_tier, "root");
      !ok) {
    return std::unexpected(ok.error());
  }
  return artifact_detail::validate_windows(data.windows, "windows");
}

Result<void> validate_artifact(const RecencyData& data) {
  if (data.schema != kSchemaRecencyV1) {
    return fail(ErrorKind::kInvalid, std::format("schema mismatch: got \"{}\", expected \"{}\"",
                                                 data.schema, kSchemaRecencyV1));
  }
  if (auto ok = artifact_detail::validate_category(data.category, "category"); !ok) {
    return ok;
  }
  const auto tier_count =
      artifact_detail::validate_tiers_and_initial(data.tiers, data.initial_tier, "root");
  if (!tier_count) {
    return std::unexpected(tier_count.error());
  }
  if (auto ok = artifact_detail::validate_windows(data.windows, "windows"); !ok) {
    return ok;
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
  if (data.schema != kSchemaSweepV3) {
    const std::string msg =
        std::format("schema mismatch: got \"{}\", expected \"{}\"", data.schema, kSchemaSweepV3);
    return fail(ErrorKind::kInvalid, msg);
  }
  if (auto ok = artifact_detail::validate_category(data.category, "category"); !ok) {
    return ok;
  }
  const auto tier_count =
      artifact_detail::validate_tiers_and_initial(data.tiers, data.initial_tier, "root");
  if (!tier_count) {
    return std::unexpected(tier_count.error());
  }
  if (auto ok = artifact_detail::validate_windows(data.windows, "windows"); !ok) {
    return ok;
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
  if (data.schema != kSchemaFullV3) {
    const std::string msg =
        std::format("schema mismatch: got \"{}\", expected \"{}\"", data.schema, kSchemaFullV3);
    return fail(ErrorKind::kInvalid, msg);
  }
  if (auto ok = artifact_detail::validate_category(data.category, "category"); !ok) {
    return ok;
  }
  const auto tier_count =
      artifact_detail::validate_tiers_and_initial(data.tiers, data.initial_tier, "root");
  if (!tier_count) {
    return std::unexpected(tier_count.error());
  }
  if (auto ok = artifact_detail::validate_windows(data.windows, "windows"); !ok) {
    return ok;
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

}  // namespace tiering::algo
