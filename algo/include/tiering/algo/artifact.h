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

#include "tiering/algo/config.h"
#include "tiering/error.h"

namespace tiering::algo {

inline constexpr std::string_view kSchemaOptV2 = "rgw-tiering-algo/opt/v2";
inline constexpr std::string_view kSchemaOptV3 = "rgw-tiering-algo/opt/v3";
inline constexpr std::string_view kSchemaSweepV2 = "rgw-tiering-algo/sweep/v2";
inline constexpr std::string_view kSchemaSweepV3 = "rgw-tiering-algo/sweep/v3";
inline constexpr std::string_view kSchemaFullV2 = "rgw-tiering-algo/full/v2";
inline constexpr std::string_view kSchemaFullV3 = "rgw-tiering-algo/full/v3";
inline constexpr std::string_view kSchemaProposalV1 = "rgw-tiering-algo/proposal/v1";
inline constexpr std::string_view kSchemaProposalV2 = "rgw-tiering-algo/proposal/v2";
inline constexpr std::string_view kSchemaPaybackV1 = "rgw-tiering-algo/payback/v1";
inline constexpr std::string_view kSchemaPaybackV2 = "rgw-tiering-algo/payback/v2";
inline constexpr std::string_view kSchemaTraceSummaryV2 = "rgw-tiering-algo/trace_summary/v2";
inline constexpr std::string_view kSchemaRecencyV1 = "rgw-tiering-algo/recency/v1";
inline constexpr std::string_view kSchemaManifestV4 = "rgw-tiering-algo/manifest/v4";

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

struct PaybackArtifactRow {
  std::string category;
  std::int64_t size_bytes = 0;
  std::string from;
  std::string to;
  double move_cost = 0.0;
  double move_cost_per_gib = 0.0;
  double saving_per_day = 0.0;
  // Empty (JSON null) when saving_per_day <= 0 (endless payback).
  std::optional<double> payback_days;

  bool operator==(const PaybackArtifactRow&) const = default;
};

struct PaybackData {
  std::string schema;
  std::vector<PaybackArtifactRow> rows;

  bool operator==(const PaybackData&) const = default;
};

struct AccessesByWindow {
  std::int64_t warmup = 0;
  std::int64_t train = 0;
  std::int64_t test = 0;

  bool operator==(const AccessesByWindow&) const = default;
};

struct TraceSummaryData {
  std::string schema;
  std::int64_t n_objects = 0;
  std::int64_t n_days = 0;
  OPTWindows windows;
  std::int64_t total_accesses = 0;
  AccessesByWindow accesses_by_window;
  std::map<std::string, std::int64_t> class_counts;
  std::map<std::string, std::int64_t> accesses_by_class;
  std::int64_t put_only_objects = 0;
  std::uint32_t max_daily_count = 0;

  bool operator==(const TraceSummaryData&) const = default;
};

struct ViolatorItem {
  std::string id;
  double violation = 0.0;
  WindowMetrics train;

  bool operator==(const ViolatorItem&) const = default;
};

struct StabilityStats {
  std::int64_t k = 0;
  std::optional<double> spearman;

  bool operator==(const StabilityStats&) const = default;
};

struct ChosenGap {
  double train_total = 0.0;
  double test_total = 0.0;

  bool operator==(const ChosenGap&) const = default;
};

struct ProposalData {
  std::string schema;
  Category category;
  std::string status;
  std::optional<std::string> chosen_id;
  std::optional<CandidateB> chosen;
  std::string baseline_id;
  std::vector<ViolatorItem> top_violators;
  std::vector<std::string> pareto;
  StabilityStats stability;
  std::optional<ChosenGap> chosen_gap;
  std::optional<std::int64_t> train_ties_with_chosen;

  bool operator==(const ProposalData&) const = default;
};

struct ManifestInputItem {
  std::string path;
  std::string sha256;

  bool operator==(const ManifestInputItem&) const = default;
};

struct ManifestData {
  std::string schema;
  std::string run_id;
  std::string simulator_revision;
  std::optional<bool> vcs_modified;
  std::string compiler;
  std::vector<std::string> tiers;
  std::int64_t base_defer_days = 0;
  std::int64_t base_max_eval_horizon_days = 0;
  // Raw JSON document matching Go's json.RawMessage.
  std::string experiment_resolved;
  std::map<std::string, ManifestInputItem> inputs;
  std::string cost_source;
  std::string cost_unit;
  std::string cost_unit_note;
  bool cost_example = false;

  bool operator==(const ManifestData&) const = default;
};

// Parses and validates manifest.experiment_resolved and ensures its file paths are absolute.
Result<Experiment> resolved_experiment(const ManifestData& data);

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
Result<void> validate_artifact(const ProposalData& data);
Result<void> validate_artifact(const PaybackData& data);
Result<void> validate_artifact(const TraceSummaryData& data);
Result<void> validate_artifact(const ManifestData& data);

// Serializes an artifact to indented Go-compatible JSON with a trailing newline.
// Fails with ErrorKind::kInvalid if any floating-point value is NaN or infinite.
Result<std::string> encode_artifact(const OPTData& data);
Result<std::string> encode_artifact(const RecencyData& data);
Result<std::string> encode_artifact(const SweepData& data);
Result<std::string> encode_artifact(const FullData& data);
Result<std::string> encode_artifact(const ProposalData& data);
Result<std::string> encode_artifact(const PaybackData& data);
Result<std::string> encode_artifact(const TraceSummaryData& data);
Result<std::string> encode_artifact(const ManifestData& data);

// Encodes and atomically writes an artifact to `path` via a temp file in the same directory.
Result<void> write_artifact(const std::filesystem::path& path, const OPTData& data);
Result<void> write_artifact(const std::filesystem::path& path, const RecencyData& data);
Result<void> write_artifact(const std::filesystem::path& path, const SweepData& data);
Result<void> write_artifact(const std::filesystem::path& path, const FullData& data);
Result<void> write_artifact(const std::filesystem::path& path, const ProposalData& data);
Result<void> write_artifact(const std::filesystem::path& path, const PaybackData& data);
Result<void> write_artifact(const std::filesystem::path& path, const TraceSummaryData& data);
Result<void> write_artifact(const std::filesystem::path& path, const ManifestData& data);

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
extern template Result<ProposalData> parse_artifact<ProposalData>(std::string_view text,
                                                                  std::string_view expected_schema);
extern template Result<PaybackData> parse_artifact<PaybackData>(std::string_view text,
                                                                std::string_view expected_schema);
extern template Result<TraceSummaryData> parse_artifact<TraceSummaryData>(
    std::string_view text, std::string_view expected_schema);
extern template Result<ManifestData> parse_artifact<ManifestData>(std::string_view text,
                                                                  std::string_view expected_schema);
extern template Result<OPTData> read_artifact<OPTData>(const std::filesystem::path& path,
                                                       std::string_view expected_schema);
extern template Result<RecencyData> read_artifact<RecencyData>(const std::filesystem::path& path,
                                                               std::string_view expected_schema);
extern template Result<SweepData> read_artifact<SweepData>(const std::filesystem::path& path,
                                                           std::string_view expected_schema);
extern template Result<FullData> read_artifact<FullData>(const std::filesystem::path& path,
                                                         std::string_view expected_schema);
extern template Result<ProposalData> read_artifact<ProposalData>(const std::filesystem::path& path,
                                                                 std::string_view expected_schema);
extern template Result<PaybackData> read_artifact<PaybackData>(const std::filesystem::path& path,
                                                               std::string_view expected_schema);
extern template Result<TraceSummaryData> read_artifact<TraceSummaryData>(
    const std::filesystem::path& path, std::string_view expected_schema);
extern template Result<ManifestData> read_artifact<ManifestData>(const std::filesystem::path& path,
                                                                 std::string_view expected_schema);

}  // namespace tiering::algo
