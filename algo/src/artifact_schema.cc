// SPDX-License-Identifier: LGPL-2.1-or-later
#include <expected>
#include <filesystem>
#include <format>
#include <string>
#include <string_view>
#include <utility>

#include "artifact_codec.h"
#include "tiering/algo/artifact.h"
#include "tiering/error.h"
#include "tiering/file_io.h"
#include "tiering/go_json.h"
#include "tiering/strict_json.h"

namespace tiering::algo {
namespace artifact_detail {

template <typename Visitor, typename T>
void describe(Visitor& v, T& value) {
  static_assert(!sizeof(T), "missing describe() specialization for artifact type");
  (void)v;
  (void)value;
}

template <typename Visitor>
void describe(Visitor& v, Category& s) {
  v.field("name", s.name);
  v.field("size_bytes", s.size_bytes);
}

template <typename Visitor>
void describe(Visitor& v, WindowMetrics& s) {
  v.field("total", s.total);
  v.field("storage", s.storage);
  v.field("access", s.access);
  v.field("move", s.move);
  v.field("eval", s.eval);
  v.field("cold_access_ratio", s.cold_access_ratio);
  v.field("mean_latency_ms", s.mean_latency_ms);
  v.nullable("transitions", s.transitions);
  v.field("eval_jobs", s.eval_jobs);
  v.nullable("tier_fraction", s.tier_fraction);
  v.nullable("ratio_to_opt", s.ratio_to_opt);
}

template <typename Visitor>
void describe(Visitor& v, OPTWindows& s) {
  v.field("train_start", s.train_start);
  v.field("split", s.split);
  v.field("end", s.end);
}

template <typename Visitor>
void describe(Visitor& v, OPTMetric& s) {
  v.field("total", s.total);
  v.field("storage", s.storage);
  v.field("access", s.access);
  v.field("move", s.move);
  v.field("transitions", s.transitions);
}

template <typename Visitor>
void describe(Visitor& v, ClassWindowMetrics& s) {
  v.field("train", s.train);
  v.field("test", s.test);
}

template <typename Visitor>
void describe(Visitor& v, OPTData& s) {
  v.field("schema", s.schema);
  v.field("category", s.category);
  v.field("tiers", s.tiers);
  v.field("initial_tier", s.initial_tier);
  v.field("windows", s.windows);
  v.field("train", s.train);
  v.field("test", s.test);
  v.field("full", s.full);
}

template <typename Visitor>
void describe(Visitor& v, RecencyData& s) {
  v.field("schema", s.schema);
  v.field("category", s.category);
  v.field("tiers", s.tiers);
  v.field("initial_tier", s.initial_tier);
  v.field("windows", s.windows);
  v.field("idle_days", s.idle_days);
  v.field("min_object_size_bytes", s.min_object_size_bytes);
  v.field("feasible", s.feasible);
  v.field("violation", s.violation);
  v.field("feasible_test", s.feasible_test);
  v.field("train", s.train);
  v.field("test", s.test);
  v.field("transitions", s.transitions);
  v.field("final_tier_fraction", s.final_tier_fraction);
  v.field("by_class", s.by_class);
}

template <typename Visitor>
void describe(Visitor& v, CandidateA& s) {
  v.field("id", s.id);
  v.field("alpha", s.alpha);
  v.field("theta", s.theta);
  v.field("min_object_size_bytes", s.min_object_size_bytes);
  v.field("feasible", s.feasible);
  v.field("violation", s.violation);
  v.field("feasible_test", s.feasible_test);
  v.field("train", s.train);
  v.field("test", s.test);
}

template <typename Visitor>
void describe(Visitor& v, ThetaGridArtifact& s) {
  v.field("min", s.min);
  v.field("max", s.max);
  v.field("rel_step", s.rel_step);
  v.field("max_points", s.max_points);
  v.nullable("extra", s.extra);
  v.field("values", s.values);
}

template <typename Visitor>
void describe(Visitor& v, OutOfRangeStats& s) {
  v.field("records", s.records);
  v.field("zero", s.zero);
  v.field("below_min", s.below_min);
  v.field("above_max", s.above_max);
}

template <typename Visitor>
void describe(Visitor& v, SweepCounts& s) {
  v.field("records_train", s.records_train);
  v.field("records_test", s.records_test);
  v.field("pairs_train", s.pairs_train);
  v.field("pairs_test", s.pairs_test);
}

template <typename Visitor>
void describe(Visitor& v, CDStats& s) {
  v.field("slice_builds", s.slice_builds);
  v.field("pair_visits", s.pair_visits);
  v.field("test_evals", s.test_evals);
}

template <typename Visitor>
void describe(Visitor& v, AlphaArtifact& s) {
  v.field("alpha", s.alpha);
  v.field("source", s.source);
  v.field("round", s.round);
  v.field("n_candidates", s.n_candidates);
  v.field("out_of_range", s.out_of_range);
  v.field("counts", s.counts);
  v.nullable("cd", s.cd);
  v.field("kept", s.kept);
  v.field("best_unconstrained", s.best_unconstrained);
  v.field("theta_star_id", s.theta_star_id);
}

template <typename Visitor>
void describe(Visitor& v, LayerAMetrics& s) {
  v.field("train", s.train);
  v.field("test", s.test);
}

template <typename Visitor>
void describe(Visitor& v, CandidateB& s) {
  v.field("id", s.id);
  v.field("alpha", s.alpha);
  v.field("theta", s.theta);
  v.field("min_object_size_bytes", s.min_object_size_bytes);
  v.field("is_baseline", s.is_baseline);
  v.field("feasible", s.feasible);
  v.field("violation", s.violation);
  v.field("feasible_test", s.feasible_test);
  v.field("train", s.train);
  v.field("test", s.test);
  v.field("layer_a", s.layer_a);
  v.field("delta_total_train", s.delta_total_train);
  v.field("delta_total_test", s.delta_total_test);
  v.field("jobs_by_path", s.jobs_by_path);
  v.nullable("final_tier_fraction", s.final_tier_fraction);
  v.field("by_class", s.by_class);
}

template <typename Visitor>
void describe(Visitor& v, SweepData& s) {
  v.field("schema", s.schema);
  v.field("category", s.category);
  v.field("tiers", s.tiers);
  v.field("initial_tier", s.initial_tier);
  v.field("windows", s.windows);
  v.field("theta_grid", s.theta_grid);
  v.field("alphas", s.alphas);
  v.field("top_k", s.top_k);
}

template <typename Visitor>
void describe(Visitor& v, FullData& s) {
  v.field("schema", s.schema);
  v.field("category", s.category);
  v.field("tiers", s.tiers);
  v.field("initial_tier", s.initial_tier);
  v.field("windows", s.windows);
  v.field("candidates", s.candidates);
}

template <typename Visitor>
void describe(Visitor& v, PaybackArtifactRow& s) {
  v.field("category", s.category);
  v.field("size_bytes", s.size_bytes);
  v.field("from", s.from);
  v.field("to", s.to);
  v.field("move_cost", s.move_cost);
  v.field("move_cost_per_gib", s.move_cost_per_gib);
  v.field("saving_per_day", s.saving_per_day);
  v.nullable("payback_days", s.payback_days);
}

template <typename Visitor>
void describe(Visitor& v, PaybackData& s) {
  v.field("schema", s.schema);
  v.field("rows", s.rows);
}

template <typename Visitor>
void describe(Visitor& v, AccessesByWindow& s) {
  v.field("warmup", s.warmup);
  v.field("train", s.train);
  v.field("test", s.test);
}

template <typename Visitor>
void describe(Visitor& v, TraceSummaryData& s) {
  v.field("schema", s.schema);
  v.field("n_objects", s.n_objects);
  v.field("n_days", s.n_days);
  v.field("windows", s.windows);
  v.field("total_accesses", s.total_accesses);
  v.field("accesses_by_window", s.accesses_by_window);
  v.field("class_counts", s.class_counts);
  v.field("accesses_by_class", s.accesses_by_class);
  v.field("put_only_objects", s.put_only_objects);
  v.field("max_daily_count", s.max_daily_count);
}

template <typename Visitor>
void describe(Visitor& v, ViolatorItem& s) {
  v.field("id", s.id);
  v.field("violation", s.violation);
  v.field("train", s.train);
}

template <typename Visitor>
void describe(Visitor& v, StabilityStats& s) {
  v.field("k", s.k);
  v.nullable("spearman", s.spearman);
}

template <typename Visitor>
void describe(Visitor& v, ChosenGap& s) {
  v.field("train_total", s.train_total);
  v.field("test_total", s.test_total);
}

template <typename Visitor>
void describe(Visitor& v, ProposalData& s) {
  v.field("schema", s.schema);
  v.field("category", s.category);
  v.field("status", s.status);
  v.nullable("chosen_id", s.chosen_id);
  v.nullable("chosen", s.chosen);
  v.field("baseline_id", s.baseline_id);
  v.field("top_violators", s.top_violators);
  v.field("pareto", s.pareto);
  v.field("stability", s.stability);
  v.nullable("chosen_gap", s.chosen_gap);
  v.nullable("train_ties_with_chosen", s.train_ties_with_chosen);
}

namespace {

template <typename T>
Result<std::string> encode_json_text(const T& value) {
  JsonEncoder encoder;
  describe(encoder, const_cast<T&>(value));
  auto dumped = go_json_dump(encoder.finish(), /*indent=*/true, /*escape_html=*/true);
  if (!dumped) {
    return std::unexpected(dumped.error());
  }
  dumped->push_back('\n');
  return std::move(*dumped);
}

template <typename T>
Result<void> write_json_file(const std::filesystem::path& path, const T& data) {
  auto text = encode_json_text(data);
  if (!text) {
    return std::unexpected(text.error());
  }
  return write_file_atomic(path, *text);
}

template <typename T>
Result<T> parse_json_text(std::string_view text, std::string_view expected_schema) {
  if (text.empty()) {
    return fail(ErrorKind::kInvalid, "artifact JSON is empty");
  }
  auto doc = parse_strict_json(text, /*allow_null=*/true);
  if (!doc) {
    return std::unexpected(doc.error());
  }
  T out{};
  JsonDecoder decoder(*doc);
  describe(decoder, out);
  if (auto ok = decoder.finish(); !ok) {
    return std::unexpected(ok.error());
  }
  if (!expected_schema.empty() && out.schema != expected_schema) {
    return fail(ErrorKind::kInvalid, std::format("schema mismatch: expected \"{}\", got \"{}\"",
                                                 expected_schema, out.schema));
  }
  if (auto ok = validate_artifact(out); !ok) {
    return std::unexpected(ok.error());
  }
  return out;
}

}  // namespace

}  // namespace artifact_detail

Result<std::string> encode_artifact(const OPTData& data) {
  return artifact_detail::encode_json_text(data);
}

Result<std::string> encode_artifact(const RecencyData& data) {
  return artifact_detail::encode_json_text(data);
}

Result<std::string> encode_artifact(const SweepData& data) {
  return artifact_detail::encode_json_text(data);
}

Result<std::string> encode_artifact(const FullData& data) {
  return artifact_detail::encode_json_text(data);
}

Result<std::string> encode_artifact(const ProposalData& data) {
  return artifact_detail::encode_json_text(data);
}

Result<std::string> encode_artifact(const PaybackData& data) {
  return artifact_detail::encode_json_text(data);
}

Result<std::string> encode_artifact(const TraceSummaryData& data) {
  return artifact_detail::encode_json_text(data);
}

Result<void> write_artifact(const std::filesystem::path& path, const OPTData& data) {
  return artifact_detail::write_json_file(path, data);
}

Result<void> write_artifact(const std::filesystem::path& path, const RecencyData& data) {
  return artifact_detail::write_json_file(path, data);
}

Result<void> write_artifact(const std::filesystem::path& path, const SweepData& data) {
  return artifact_detail::write_json_file(path, data);
}

Result<void> write_artifact(const std::filesystem::path& path, const FullData& data) {
  return artifact_detail::write_json_file(path, data);
}

Result<void> write_artifact(const std::filesystem::path& path, const ProposalData& data) {
  return artifact_detail::write_json_file(path, data);
}

Result<void> write_artifact(const std::filesystem::path& path, const PaybackData& data) {
  return artifact_detail::write_json_file(path, data);
}

Result<void> write_artifact(const std::filesystem::path& path, const TraceSummaryData& data) {
  return artifact_detail::write_json_file(path, data);
}

template <typename T>
Result<T> parse_artifact(std::string_view text, std::string_view expected_schema) {
  return artifact_detail::parse_json_text<T>(text, expected_schema);
}

template <typename T>
Result<T> read_artifact(const std::filesystem::path& path, std::string_view expected_schema) {
  auto text = read_file(path);
  if (!text) {
    return std::unexpected(text.error());
  }
  return parse_artifact<T>(*text, expected_schema);
}

template Result<OPTData> parse_artifact<OPTData>(std::string_view text,
                                                 std::string_view expected_schema);
template Result<RecencyData> parse_artifact<RecencyData>(std::string_view text,
                                                         std::string_view expected_schema);
template Result<SweepData> parse_artifact<SweepData>(std::string_view text,
                                                     std::string_view expected_schema);
template Result<FullData> parse_artifact<FullData>(std::string_view text,
                                                   std::string_view expected_schema);
template Result<ProposalData> parse_artifact<ProposalData>(std::string_view text,
                                                           std::string_view expected_schema);
template Result<PaybackData> parse_artifact<PaybackData>(std::string_view text,
                                                         std::string_view expected_schema);
template Result<TraceSummaryData> parse_artifact<TraceSummaryData>(
    std::string_view text, std::string_view expected_schema);
template Result<OPTData> read_artifact<OPTData>(const std::filesystem::path& path,
                                                std::string_view expected_schema);
template Result<RecencyData> read_artifact<RecencyData>(const std::filesystem::path& path,
                                                        std::string_view expected_schema);
template Result<SweepData> read_artifact<SweepData>(const std::filesystem::path& path,
                                                    std::string_view expected_schema);
template Result<FullData> read_artifact<FullData>(const std::filesystem::path& path,
                                                  std::string_view expected_schema);
template Result<ProposalData> read_artifact<ProposalData>(const std::filesystem::path& path,
                                                          std::string_view expected_schema);
template Result<PaybackData> read_artifact<PaybackData>(const std::filesystem::path& path,
                                                        std::string_view expected_schema);
template Result<TraceSummaryData> read_artifact<TraceSummaryData>(const std::filesystem::path& path,
                                                                  std::string_view expected_schema);

}  // namespace tiering::algo
