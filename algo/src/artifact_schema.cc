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

Result<void> write_artifact(const std::filesystem::path& path, const OPTData& data) {
  auto text = encode_artifact(data);
  if (!text) {
    return std::unexpected(text.error());
  }
  return artifact_detail::write_file_atomic(path, *text);
}

Result<void> write_artifact(const std::filesystem::path& path, const RecencyData& data) {
  auto text = encode_artifact(data);
  if (!text) {
    return std::unexpected(text.error());
  }
  return artifact_detail::write_file_atomic(path, *text);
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
template Result<OPTData> read_artifact<OPTData>(const std::filesystem::path& path,
                                                std::string_view expected_schema);
template Result<RecencyData> read_artifact<RecencyData>(const std::filesystem::path& path,
                                                        std::string_view expected_schema);

}  // namespace tiering::algo
