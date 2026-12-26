// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "tiering/error.h"

namespace tiering::algo {

inline constexpr std::string_view kSchemaOptV2 = "rgw-tiering-algo/opt/v2";
inline constexpr std::string_view kSchemaOptV3 = "rgw-tiering-algo/opt/v3";
inline constexpr std::string_view kSchemaRecencyV1 = "rgw-tiering-algo/recency/v1";

// Formats candidate parameters into the canonical ID "a=<alpha>;t=<theta,...>;m=<m>" using Go's
// strconv.FormatFloat(x, 'g', -1, 64) representation for alpha and each theta.
std::string format_candidate_id(double alpha, std::span<const double> theta,
                                std::int64_t min_object_size_bytes);

struct Category {
  std::string name;
  std::int64_t size_bytes = 0;

  bool operator==(const Category&) const = default;
};

struct WindowMetrics {
  double total = 0.0;
  double storage = 0.0;
  double access = 0.0;
  double move = 0.0;
  double eval = 0.0;
  std::vector<double> cold_access_ratio;
  double mean_latency_ms = 0.0;
  std::optional<std::map<std::string, std::int64_t>> transitions;
  std::int64_t eval_jobs = 0;
  std::optional<std::vector<double>> tier_fraction;
  std::optional<double> ratio_to_opt;

  bool operator==(const WindowMetrics&) const = default;
};

struct OPTWindows {
  std::int64_t train_start = 0;
  std::int64_t split = 0;
  std::int64_t end = 0;

  bool operator==(const OPTWindows&) const = default;
};

struct OPTMetric {
  double total = 0.0;
  double storage = 0.0;
  double access = 0.0;
  double move = 0.0;
  std::int64_t transitions = 0;

  bool operator==(const OPTMetric&) const = default;
};

struct ClassWindowMetrics {
  WindowMetrics train;
  WindowMetrics test;

  bool operator==(const ClassWindowMetrics&) const = default;
};

struct OPTData {
  std::string schema;
  Category category;
  std::vector<std::string> tiers;
  std::string initial_tier;
  OPTWindows windows;
  OPTMetric train;
  OPTMetric test;
  OPTMetric full;

  bool operator==(const OPTData&) const = default;
};

struct RecencyData {
  std::string schema;
  Category category;
  std::vector<std::string> tiers;
  std::string initial_tier;
  OPTWindows windows;
  std::vector<std::int64_t> idle_days;
  std::int64_t min_object_size_bytes = 0;
  bool feasible = false;
  double violation = 0.0;
  bool feasible_test = false;
  WindowMetrics train;
  WindowMetrics test;
  std::map<std::string, std::int64_t> transitions;
  std::vector<double> final_tier_fraction;
  std::map<std::string, ClassWindowMetrics> by_class;

  bool operator==(const RecencyData&) const = default;
};

enum class MetricsLayer {
  kA,  // tier_fraction must be present with length T.
  kB,  // tier_fraction must be null.
};

Result<void> validate_window_metrics(const WindowMetrics& metrics, std::size_t tier_count,
                                     MetricsLayer layer, std::string_view path);

Result<void> validate_artifact(const OPTData& data);
Result<void> validate_artifact(const RecencyData& data);

// Serializes an artifact to indented Go-compatible JSON with a trailing newline.
// Fails with ErrorKind::kInvalid if any floating-point value is NaN or infinite.
Result<std::string> encode_artifact(const OPTData& data);
Result<std::string> encode_artifact(const RecencyData& data);

// Encodes and atomically writes an artifact to `path` via a temp file in the same directory.
Result<void> write_artifact(const std::filesystem::path& path, const OPTData& data);
Result<void> write_artifact(const std::filesystem::path& path, const RecencyData& data);

// Strictly parses, checks `expected_schema` (when non-empty), and validates an artifact document.
template <typename T>
Result<T> parse_artifact(std::string_view text, std::string_view expected_schema = {});

// Reads a file and decodes it with parse_artifact().
template <typename T>
Result<T> read_artifact(const std::filesystem::path& path, std::string_view expected_schema = {});

extern template Result<OPTData> parse_artifact<OPTData>(std::string_view text,
                                                        std::string_view expected_schema);
extern template Result<RecencyData> parse_artifact<RecencyData>(std::string_view text,
                                                                std::string_view expected_schema);
extern template Result<OPTData> read_artifact<OPTData>(const std::filesystem::path& path,
                                                       std::string_view expected_schema);
extern template Result<RecencyData> read_artifact<RecencyData>(const std::filesystem::path& path,
                                                               std::string_view expected_schema);

}  // namespace tiering::algo
