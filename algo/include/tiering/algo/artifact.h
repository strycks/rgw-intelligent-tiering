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
inline constexpr std::string_view kSchemaSweepV2 = "rgw-tiering-algo/sweep/v2";
inline constexpr std::string_view kSchemaSweepV3 = "rgw-tiering-algo/sweep/v3";
inline constexpr std::string_view kSchemaFullV2 = "rgw-tiering-algo/full/v2";
inline constexpr std::string_view kSchemaFullV3 = "rgw-tiering-algo/full/v3";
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

struct CandidateA {
  std::string id;
  double alpha = 0.0;
  std::vector<double> theta;
  std::int64_t min_object_size_bytes = 0;
  bool feasible = false;
  double violation = 0.0;
  bool feasible_test = false;
  WindowMetrics train;
  WindowMetrics test;

  bool operator==(const CandidateA&) const = default;
};

struct ThetaGridArtifact {
  double min = 0.0;
  double max = 0.0;
  double rel_step = 0.0;
  std::int64_t max_points = 0;
  std::optional<std::vector<double>> extra;
  std::vector<double> values;

  bool operator==(const ThetaGridArtifact&) const = default;
};

struct OutOfRangeStats {
  std::int64_t records = 0;
  std::int64_t zero = 0;
  std::int64_t below_min = 0;
  std::int64_t above_max = 0;

  bool operator==(const OutOfRangeStats&) const = default;
};

struct SweepCounts {
  std::int64_t records_train = 0;
  std::int64_t records_test = 0;
  std::int64_t pairs_train = 0;
  std::int64_t pairs_test = 0;

  bool operator==(const SweepCounts&) const = default;
};

struct CDStats {
  std::int64_t slice_builds = 0;
  std::int64_t pair_visits = 0;
  std::int64_t test_evals = 0;

  bool operator==(const CDStats&) const = default;
};

struct AlphaArtifact {
  double alpha = 0.0;
  std::string source;
  std::int64_t round = 0;
  std::int64_t n_candidates = 0;
  OutOfRangeStats out_of_range;
  SweepCounts counts;
  std::optional<CDStats> cd;
  std::vector<CandidateA> kept;
  CandidateA best_unconstrained;
  std::string theta_star_id;

  bool operator==(const AlphaArtifact&) const = default;
};

struct LayerAMetrics {
  WindowMetrics train;
  WindowMetrics test;

  bool operator==(const LayerAMetrics&) const = default;
};

struct CandidateB {
  std::string id;
  double alpha = 0.0;
  std::vector<double> theta;
  std::int64_t min_object_size_bytes = 0;
  bool is_baseline = false;
  bool feasible = false;
  double violation = 0.0;
  bool feasible_test = false;
  WindowMetrics train;
  WindowMetrics test;
  LayerAMetrics layer_a;
  double delta_total_train = 0.0;
  double delta_total_test = 0.0;
  std::map<std::string, std::int64_t> jobs_by_path;
  std::optional<std::vector<double>> final_tier_fraction;
  std::map<std::string, ClassWindowMetrics> by_class;

  bool operator==(const CandidateB&) const = default;
};

struct SweepData {
  std::string schema;
  Category category;
  std::vector<std::string> tiers;
  std::string initial_tier;
  OPTWindows windows;
  ThetaGridArtifact theta_grid;
  std::vector<AlphaArtifact> alphas;
  std::vector<CandidateA> top_k;

  bool operator==(const SweepData&) const = default;
};

struct FullData {
  std::string schema;
  Category category;
  std::vector<std::string> tiers;
  std::string initial_tier;
  OPTWindows windows;
  std::vector<CandidateB> candidates;

  bool operator==(const FullData&) const = default;
};

enum class MetricsLayer {
  kA,  // tier_fraction must be present with length T.
  kB,  // tier_fraction must be null.
};

Result<void> validate_window_metrics(const WindowMetrics& metrics, std::size_t tier_count,
                                     MetricsLayer layer, std::string_view path);

Result<void> validate_artifact(const OPTData& data);
Result<void> validate_artifact(const RecencyData& data);
Result<void> validate_artifact(const SweepData& data);
Result<void> validate_artifact(const FullData& data);

// Serializes an artifact to indented Go-compatible JSON with a trailing newline.
// Fails with ErrorKind::kInvalid if any floating-point value is NaN or infinite.
Result<std::string> encode_artifact(const OPTData& data);
Result<std::string> encode_artifact(const RecencyData& data);
Result<std::string> encode_artifact(const SweepData& data);
Result<std::string> encode_artifact(const FullData& data);

// Encodes and atomically writes an artifact to `path` via a temp file in the same directory.
Result<void> write_artifact(const std::filesystem::path& path, const OPTData& data);
Result<void> write_artifact(const std::filesystem::path& path, const RecencyData& data);
Result<void> write_artifact(const std::filesystem::path& path, const SweepData& data);
Result<void> write_artifact(const std::filesystem::path& path, const FullData& data);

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
extern template Result<SweepData> parse_artifact<SweepData>(std::string_view text,
                                                            std::string_view expected_schema);
extern template Result<FullData> parse_artifact<FullData>(std::string_view text,
                                                          std::string_view expected_schema);
extern template Result<OPTData> read_artifact<OPTData>(const std::filesystem::path& path,
                                                       std::string_view expected_schema);
extern template Result<RecencyData> read_artifact<RecencyData>(const std::filesystem::path& path,
                                                               std::string_view expected_schema);
extern template Result<SweepData> read_artifact<SweepData>(const std::filesystem::path& path,
                                                           std::string_view expected_schema);
extern template Result<FullData> read_artifact<FullData>(const std::filesystem::path& path,
                                                         std::string_view expected_schema);

}  // namespace tiering::algo
