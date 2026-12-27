// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/algo/cost.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <format>
#include <functional>
#include <limits>
#include <map>
#include <nlohmann/json.hpp>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tiering/error.h"
#include "tiering/file_io.h"
#include "tiering/policy.h"
#include "tiering/strict_json.h"
#include "tiering/text.h"

namespace tiering::algo {
namespace {

Result<void> check_price(std::int64_t value, std::string_view field, std::int64_t min_value = 0) {
  if (value < min_value || value > kMaxIntPrice) {
    return fail(ErrorKind::kInvalid, std::format("field \"{}\" value {} out of bounds [{}, {}]",
                                                 field, value, min_value, kMaxIntPrice));
  }
  return {};
}

std::string join_names(const std::vector<std::string>& names) {
  std::string out = "[";
  for (std::size_t i = 0; i < names.size(); ++i) {
    if (i > 0) {
      out += ", ";
    }
    out += names[i];
  }
  out += "]";
  return out;
}

double lookup_double(const std::map<std::string, double, std::less<>>& map,
                     std::string_view key) noexcept {
  const auto it = map.find(key);
  return it == map.end() ? 0.0 : it->second;
}

}  // namespace

void CostModel::init_derived() {
  read_per_gib_.clear();
  write_per_gib_.clear();
  trans_per_1000_.clear();

  for (const auto& [name, tier] : tiers) {
    const auto media_it = media.find(tier.media);
    const double io_cost =
        media_it == media.end() ? 0.0 : static_cast<double>(media_it->second.io_per_gib);
    read_per_gib_[name] = io_cost * 1.0;
    write_per_gib_[name] =
        (io_cost * static_cast<double>(tier.ec_k + tier.ec_m)) / static_cast<double>(tier.ec_k);
    trans_per_1000_[name];
  }

  for (const auto& tr : transitions) {
    trans_per_1000_[tr.from][tr.to] = tr.per_1000;
  }
}

double CostModel::read_per_gib(std::string_view tier) const noexcept {
  return lookup_double(read_per_gib_, tier);
}

double CostModel::write_per_gib(std::string_view tier) const noexcept {
  return lookup_double(write_per_gib_, tier);
}

double CostModel::storage_cost(std::int64_t size_bytes, std::string_view tier) const noexcept {
  const auto it = tiers.find(std::string(tier));
  if (it == tiers.end()) {
    return 0.0;
  }
  const std::int64_t billable =
      it->second.min_billable_bytes > size_bytes ? it->second.min_billable_bytes : size_bytes;
  const double b = static_cast<double>(billable) / kGiBBytes;
  return b * static_cast<double>(it->second.storage_per_gib_day);
}

double CostModel::access_cost(std::int64_t size_bytes, std::string_view tier,
                              std::uint32_t count) const noexcept {
  if (count == 0) {
    return 0.0;
  }
  const auto it = tiers.find(std::string(tier));
  if (it == tiers.end()) {
    return 0.0;
  }
  const double g = static_cast<double>(size_bytes) / kGiBBytes;
  const double per_access =
      (static_cast<double>(it->second.get_per_1000) / 1000.0) + (g * read_per_gib(tier));
  return static_cast<double>(count) * per_access;
}

double CostModel::day_cost(std::int64_t size_bytes, std::string_view tier,
                           std::uint32_t count) const noexcept {
  return storage_cost(size_bytes, tier) + access_cost(size_bytes, tier, count);
}

double CostModel::move_cost(std::int64_t size_bytes, std::string_view from_tier,
                            std::string_view to_tier) const noexcept {
  if (from_tier == to_tier) {
    return 0.0;
  }
  std::int64_t per_1000 = 0;
  if (const auto from_it = trans_per_1000_.find(from_tier); from_it != trans_per_1000_.end()) {
    if (const auto to_it = from_it->second.find(to_tier); to_it != from_it->second.end()) {
      per_1000 = to_it->second;
    }
  }
  const double fixed = static_cast<double>(per_1000) / 1000.0;
  const double g = static_cast<double>(size_bytes) / kGiBBytes;
  const double io_cost = g * (read_per_gib(from_tier) + write_per_gib(to_tier));
  return fixed + io_cost;
}

std::vector<PaybackRow> CostModel::payback_table() const {
  struct SizeEntry {
    std::int64_t bytes;
    const char* label;
  };

  struct PairEntry {
    const char* from;
    const char* to;
  };

  constexpr std::array<SizeEntry, 8> kSizes{{
      {std::int64_t{4} * 1024, "4 KiB"},
      {std::int64_t{64} * 1024, "64 KiB"},
      {std::int64_t{128} * 1024, "128 KiB"},
      {std::int64_t{1024} * 1024, "1 MiB"},
      {std::int64_t{16} * 1024 * 1024, "16 MiB"},
      {std::int64_t{128} * 1024 * 1024, "128 MiB"},
      {std::int64_t{1024} * 1024 * 1024, "1 GiB"},
      {std::int64_t{16} * 1024 * 1024 * 1024, "16 GiB"},
  }};
  constexpr std::array<PairEntry, 3> kDownwardPairs{{
      {"STANDARD", "COLD"},
      {"STANDARD", "GLACIER"},
      {"COLD", "GLACIER"},
  }};

  std::vector<PaybackRow> rows;
  for (const auto& sz : kSizes) {
    for (const auto& pair : kDownwardPairs) {
      if (!tiers.contains(pair.from) || !tiers.contains(pair.to)) {
        continue;
      }
      const double mv_cost = move_cost(sz.bytes, pair.from, pair.to);
      const double mv_per_gib = mv_cost / (static_cast<double>(sz.bytes) / kGiBBytes);
      const double saving = storage_cost(sz.bytes, pair.from) - storage_cost(sz.bytes, pair.to);
      double payback = std::numeric_limits<double>::infinity();
      if (saving > 0.0) {
        payback = mv_cost / saving;
      }
      rows.push_back(PaybackRow{
          .size_bytes = sz.bytes,
          .size_label = sz.label,
          .from_tier = pair.from,
          .to_tier = pair.to,
          .move_cost = mv_cost,
          .move_cost_per_gib = mv_per_gib,
          .daily_saving = saving,
          .payback_days = payback,
      });
    }
  }
  return rows;
}

Result<void> validate_cost_model(const CostModel& model) {
  if (model.schema != kExpectedCostSchema) {
    return fail(ErrorKind::kInvalid, std::format("field \"schema\" must be \"{}\", got \"{}\"",
                                                 kExpectedCostSchema, model.schema));
  }
  if (is_blank(model.source)) {
    return fail(ErrorKind::kInvalid, "field \"source\" must be a non-empty string");
  }
  if (is_blank(model.unit)) {
    return fail(ErrorKind::kInvalid, "field \"unit\" must be a non-empty string");
  }
  if (model.media.empty()) {
    return fail(ErrorKind::kInvalid, "field \"media\" must define at least one media type");
  }
  for (const auto& [name, med] : model.media) {
    if (auto ok = check_price(med.io_per_gib, std::format("media.{}.io_per_gib", name)); !ok) {
      return ok;
    }
  }

  if (model.tiers.empty()) {
    return fail(ErrorKind::kInvalid, "field \"tiers\" must define at least one tier");
  }
  for (const auto& [name, tier] : model.tiers) {
    if (is_blank(tier.media)) {
      return fail(ErrorKind::kInvalid,
                  std::format("field \"tiers.{}.media\" must be a non-empty string", name));
    }
    if (!model.media.contains(tier.media)) {
      return fail(ErrorKind::kInvalid,
                  std::format("field \"tiers.{}.media\" references undefined media \"{}\"", name,
                              tier.media));
    }
    if (auto ok = check_price(tier.ec_k, std::format("tiers.{}.ec_k", name), 1); !ok) {
      return ok;
    }
    if (auto ok = check_price(tier.ec_m, std::format("tiers.{}.ec_m", name)); !ok) {
      return ok;
    }
    if (auto ok = check_price(tier.storage_per_gib_day,
                              std::format("tiers.{}.storage_per_gib_day", name));
        !ok) {
      return ok;
    }
    if (auto ok = check_price(tier.get_per_1000, std::format("tiers.{}.get_per_1000", name)); !ok) {
      return ok;
    }
    if (auto ok = check_price(tier.put_per_1000, std::format("tiers.{}.put_per_1000", name)); !ok) {
      return ok;
    }
    if (auto ok =
            check_price(tier.min_billable_bytes, std::format("tiers.{}.min_billable_bytes", name));
        !ok) {
      return ok;
    }
    if (auto ok = check_price(tier.latency_ms, std::format("tiers.{}.latency_ms", name)); !ok) {
      return ok;
    }
  }

  std::set<std::pair<std::string, std::string>> seen_pairs;
  for (std::size_t i = 0; i < model.transitions.size(); ++i) {
    const auto& tr = model.transitions[i];
    if (!model.tiers.contains(tr.from)) {
      return fail(
          ErrorKind::kInvalid,
          std::format("field \"transitions[{}].from\" references unknown tier \"{}\"", i, tr.from));
    }
    if (!model.tiers.contains(tr.to)) {
      return fail(
          ErrorKind::kInvalid,
          std::format("field \"transitions[{}].to\" references unknown tier \"{}\"", i, tr.to));
    }
    if (tr.from == tr.to) {
      return fail(ErrorKind::kInvalid,
                  std::format("transitions[{}] from and to cannot be identical: {}->{}", i, tr.from,
                              tr.to));
    }
    if (tr.kind != "lifecycle" && tr.kind != "copy") {
      return fail(ErrorKind::kInvalid,
                  std::format("field \"transitions[{}].kind\" must be \"lifecycle\" or \"copy\", "
                              "got \"{}\"",
                              i, tr.kind));
    }
    if (auto ok = check_price(tr.per_1000, std::format("transitions[{}].per_1000", i)); !ok) {
      return ok;
    }
    if (!seen_pairs.emplace(tr.from, tr.to).second) {
      return fail(ErrorKind::kInvalid,
                  std::format("duplicate transition pair: {}->{}", tr.from, tr.to));
    }
  }

  const std::size_t tier_count = model.tiers.size();
  if (tier_count > 1U && tier_count > std::numeric_limits<std::size_t>::max() / (tier_count - 1U)) {
    return fail(ErrorKind::kInvalid, "too many tiers in cost model");
  }
  const std::size_t expected_pairs = tier_count * (tier_count - 1U);
  if (model.transitions.size() != expected_pairs) {
    return fail(ErrorKind::kInvalid,
                std::format("field \"transitions\" expected {} pairs for {} tiers, got {}",
                            expected_pairs, tier_count, model.transitions.size()));
  }

  if (auto ok = check_price(model.evaluation.per_job, "evaluation.per_job"); !ok) {
    return ok;
  }
  return {};
}

Result<void> validate_against_policy(const CostModel& model, const Policy& policy) {
  std::set<std::string> cost_tiers;
  for (const auto& [name, _] : model.tiers) {
    cost_tiers.insert(name);
  }
  std::set<std::string> policy_tiers;
  for (const auto& tier : policy.tiers) {
    policy_tiers.insert(tier.storage_class);
  }

  std::vector<std::string> missing;
  for (const auto& name : policy_tiers) {
    if (!cost_tiers.contains(name)) {
      missing.push_back(name);
    }
  }
  std::vector<std::string> extra;
  for (const auto& name : cost_tiers) {
    if (!policy_tiers.contains(name)) {
      extra.push_back(name);
    }
  }
  if (!missing.empty() || !extra.empty()) {
    return fail(ErrorKind::kInvalid,
                std::format("cost tiers mismatch with policy: missing {}, extra {}",
                            join_names(missing), join_names(extra)));
  }
  return {};
}

Result<CostModel> parse_cost_model(std::string_view text) {
  auto doc = parse_strict_json(text);
  if (!doc) {
    return std::unexpected(doc.error());
  }

  CostModel model;
  nlohmann::json raw_media;
  nlohmann::json raw_tiers;
  std::vector<nlohmann::json> raw_transitions;
  nlohmann::json raw_evaluation;

  JsonFields fields(*doc);
  fields.required("schema", model.schema)
      .required("example", model.example)
      .required("source", model.source)
      .required("unit", model.unit)
      .optional("unit_note", model.unit_note)
      .required("media", raw_media)
      .required("tiers", raw_tiers)
      .required("transitions", raw_transitions)
      .required("evaluation", raw_evaluation);
  if (auto ok = fields.finish(); !ok) {
    return std::unexpected(ok.error());
  }

  for (const auto& [name, item] : raw_media.items()) {
    const std::string path = std::format("media.{}", name);
    if (!item.is_object()) {
      return fail(ErrorKind::kInvalid, std::format("field \"{}\" must be an object", path));
    }
    Media m;
    JsonFields mf(item, path);
    mf.required("io_per_gib", m.io_per_gib);
    if (auto ok = mf.finish(); !ok) {
      return std::unexpected(ok.error());
    }
    model.media.emplace(name, m);
  }

  for (const auto& [name, item] : raw_tiers.items()) {
    const std::string path = std::format("tiers.{}", name);
    if (!item.is_object()) {
      return fail(ErrorKind::kInvalid, std::format("field \"{}\" must be an object", path));
    }
    CostTier t;
    JsonFields tf(item, path);
    tf.optional("ref_class", t.ref_class)
        .required("media", t.media)
        .required("ec_k", t.ec_k)
        .required("ec_m", t.ec_m)
        .required("storage_per_gib_day", t.storage_per_gib_day)
        .required("get_per_1000", t.get_per_1000)
        .required("put_per_1000", t.put_per_1000)
        .required("min_billable_bytes", t.min_billable_bytes)
        .required("latency_ms", t.latency_ms);
    if (auto ok = tf.finish(); !ok) {
      return std::unexpected(ok.error());
    }
    model.tiers.emplace(name, std::move(t));
  }

  model.transitions.reserve(raw_transitions.size());
  for (std::size_t i = 0; i < raw_transitions.size(); ++i) {
    const std::string path = std::format("transitions[{}]", i);
    if (!raw_transitions[i].is_object()) {
      return fail(ErrorKind::kInvalid, std::format("field \"{}\" must be an object", path));
    }
    TransitionCost tr;
    JsonFields trf(raw_transitions[i], path);
    trf.required("from", tr.from)
        .required("to", tr.to)
        .required("kind", tr.kind)
        .required("per_1000", tr.per_1000);
    if (auto ok = trf.finish(); !ok) {
      return std::unexpected(ok.error());
    }
    model.transitions.push_back(std::move(tr));
  }

  {
    JsonFields ef(raw_evaluation, "evaluation");
    ef.required("per_job", model.evaluation.per_job);
    if (auto ok = ef.finish(); !ok) {
      return std::unexpected(ok.error());
    }
  }

  if (auto ok = validate_cost_model(model); !ok) {
    return std::unexpected(ok.error());
  }
  model.init_derived();
  return model;
}

Result<CostModel> load_cost_model(const std::filesystem::path& path) {
  auto text = read_file(path);
  if (!text) {
    return fail(text.error().kind,
                std::format("read cost file \"{}\": {}", path.string(), text.error().message),
                text.error().code);
  }
  return parse_cost_model(*text);
}

}  // namespace tiering::algo
