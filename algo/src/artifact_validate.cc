// SPDX-License-Identifier: LGPL-2.1-or-later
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

}  // namespace tiering::algo
