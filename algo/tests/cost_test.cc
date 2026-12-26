// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/algo/cost.h"

#include <gtest/gtest.h>

#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <ios>
#include <iterator>
#include <limits>
#include <map>
#include <nlohmann/json.hpp>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tiering/policy.h"
#include "tiering/strict_json.h"

namespace tiering::algo {
namespace {

std::string read_file(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  EXPECT_TRUE(in.is_open()) << path;
  return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

template <typename Fn>
std::string mutate_json(std::string_view base, Fn&& fn) {
  auto doc = nlohmann::json::parse(base);
  fn(doc);
  return doc.dump();
}

void expect_parse_error_contains(std::string_view json_text, std::string_view substr) {
  const auto res = parse_cost_model(json_text);
  ASSERT_FALSE(res.has_value()) << "expected error containing \"" << substr << "\"";
  EXPECT_NE(res.error().message.find(substr), std::string::npos)
      << "error \"" << res.error().message << "\" does not contain \"" << substr << "\"";
}

std::uint64_t double_bits(double v) noexcept { return std::bit_cast<std::uint64_t>(v); }

Policy load_test_policy(const std::filesystem::path& path) {
  const auto doc = parse_strict_json(read_file(path));
  EXPECT_TRUE(doc.has_value()) << (doc ? "" : doc.error().message);
  Policy p;
  std::vector<nlohmann::json> raw_tiers;
  JsonFields fields(*doc);
  fields.required("ewma_alpha", p.ewma_alpha)
      .required("tiers", raw_tiers)
      .required("min_object_size_bytes", p.min_object_size_bytes)
      .required("defer_days", p.defer_days)
      .required("max_eval_horizon_days", p.max_eval_horizon_days);
  EXPECT_TRUE(fields.finish().has_value());
  for (const auto& rt : raw_tiers) {
    Tier t;
    JsonFields tf(rt);
    tf.required("storage_class", t.storage_class)
        .required("also_matches", t.also_matches)
        .required("min_score", t.min_score);
    EXPECT_TRUE(tf.finish().has_value());
    p.tiers.push_back(std::move(t));
  }
  return p;
}

TEST(Cost, RejectsInvalidModelsMissingFieldsNullsAndBounds) {
  const std::string valid =
      read_file(std::filesystem::path(TIERING_ALGO_EXAMPLE_DIR) / "cost.aws-us-east-1.json");

  // Basic invalid cases
  expect_parse_error_contains(
      mutate_json(valid, [](nlohmann::json& j) { j["schema"] = "invalid/v1"; }), "schema");
  expect_parse_error_contains(mutate_json(valid, [](nlohmann::json& j) { j.erase("example"); }),
                              "example");
  expect_parse_error_contains(
      mutate_json(valid, [](nlohmann::json& j) { j["min_storage_days"] = 30; }),
      "min_storage_days");
  expect_parse_error_contains(
      mutate_json(valid, [](nlohmann::json& j) { j["tiers"].erase("GLACIER"); }), "transitions");
  expect_parse_error_contains(mutate_json(valid,
                                          [](nlohmann::json& j) {
                                            auto& tr = j["transitions"];
                                            tr.erase(tr.end() - 1);
                                          }),
                              "transitions");
  expect_parse_error_contains(mutate_json(valid,
                                          [](nlohmann::json& j) {
                                            auto& tr = j["transitions"];
                                            tr.push_back(tr[0]);
                                          }),
                              "duplicate");
  expect_parse_error_contains(
      mutate_json(valid,
                  [](nlohmann::json& j) { j["tiers"]["STANDARD"]["storage_per_gib_day"] = -1; }),
      "storage_per_gib_day");

  // Float price rejected
  std::string float_price = valid;
  const auto pos = float_price.find("\"storage_per_gib_day\": 77");
  ASSERT_NE(pos, std::string::npos);
  float_price.replace(pos, 25, "\"storage_per_gib_day\": 77.5");
  expect_parse_error_contains(float_price, "storage_per_gib_day");

  // Required root fields missing or null
  for (const auto& field :
       {"schema", "example", "source", "unit", "media", "tiers", "transitions", "evaluation"}) {
    SCOPED_TRACE(std::string("root ") + field);
    expect_parse_error_contains(mutate_json(valid, [&](nlohmann::json& j) { j.erase(field); }),
                                field);
    expect_parse_error_contains(mutate_json(valid, [&](nlohmann::json& j) { j[field] = nullptr; }),
                                field);
  }

  // Required tier fields missing or null
  for (const auto& field : {"media", "ec_k", "ec_m", "storage_per_gib_day", "get_per_1000",
                            "put_per_1000", "min_billable_bytes", "latency_ms"}) {
    SCOPED_TRACE(std::string("tier ") + field);
    expect_parse_error_contains(
        mutate_json(valid, [&](nlohmann::json& j) { j["tiers"]["COLD"].erase(field); }), field);
    expect_parse_error_contains(
        mutate_json(valid, [&](nlohmann::json& j) { j["tiers"]["COLD"][field] = nullptr; }), field);
  }

  // Missing media / evaluation / transition fields
  expect_parse_error_contains(
      mutate_json(valid, [](nlohmann::json& j) { j["media"]["ssd"].erase("io_per_gib"); }),
      "io_per_gib");
  expect_parse_error_contains(
      mutate_json(valid, [](nlohmann::json& j) { j["evaluation"].erase("per_job"); }), "per_job");
  for (const auto& field : {"from", "to", "kind", "per_1000"}) {
    expect_parse_error_contains(
        mutate_json(valid, [&](nlohmann::json& j) { j["transitions"][0].erase(field); }), field);
  }

  // Price limits: 2^53 allowed; 2^53+1 rejected; ec_k = 0 rejected; ec_k = 1 allowed
  EXPECT_TRUE(parse_cost_model(mutate_json(valid, [](nlohmann::json& j) {
                j["tiers"]["STANDARD"]["storage_per_gib_day"] = kMaxIntPrice;
              })).has_value());
  expect_parse_error_contains(mutate_json(valid,
                                          [](nlohmann::json& j) {
                                            j["tiers"]["STANDARD"]["storage_per_gib_day"] =
                                                kMaxIntPrice + 1;
                                          }),
                              "storage_per_gib_day");
  EXPECT_TRUE(parse_cost_model(mutate_json(valid, [](nlohmann::json& j) {
                j["tiers"]["STANDARD"]["ec_k"] = 1;
              })).has_value());
  expect_parse_error_contains(
      mutate_json(valid, [](nlohmann::json& j) { j["tiers"]["STANDARD"]["ec_k"] = 0; }), "ec_k");

  // Undefined media, identical transition pair, invalid transition kind
  expect_parse_error_contains(mutate_json(valid, [](nlohmann::json& j) { j["source"] = "\u3000"; }),
                              "source");
  expect_parse_error_contains(mutate_json(valid, [](nlohmann::json& j) { j["unit"] = "\u00a0"; }),
                              "unit");
  expect_parse_error_contains(
      mutate_json(valid, [](nlohmann::json& j) { j["tiers"]["COLD"]["media"] = "\u3000"; }),
      "tiers.COLD.media");
  expect_parse_error_contains(
      mutate_json(valid, [](nlohmann::json& j) { j["tiers"]["COLD"]["media"] = "tape"; }),
      "tiers.COLD.media");
  expect_parse_error_contains(mutate_json(valid,
                                          [](nlohmann::json& j) {
                                            j["transitions"][0]["from"] = "COLD";
                                            j["transitions"][0]["to"] = "COLD";
                                          }),
                              "identical");
  expect_parse_error_contains(
      mutate_json(valid, [](nlohmann::json& j) { j["transitions"][0]["kind"] = "magic"; }),
      "transitions[0].kind");

  // Trailing data
  expect_parse_error_contains(valid + " {}", "invalid JSON");

  // Directory load returns an error instead of throwing.
  EXPECT_FALSE(load_cost_model(std::filesystem::temp_directory_path()).has_value());
}

TEST(Cost, ComputesCostsAndPaybackTableAndMatchesExamples) {
  const auto aws =
      load_cost_model(std::filesystem::path(TIERING_ALGO_EXAMPLE_DIR) / "cost.aws-us-east-1.json");
  ASSERT_TRUE(aws.has_value()) << aws.error().message;

  // min_billable_bytes applied for COLD (128 KiB) on 64 KiB object
  const std::int64_t size_64kib = std::int64_t{64} * 1024;
  EXPECT_DOUBLE_EQ(aws->storage_cost(size_64kib, "COLD"), (131072.0 / kGiBBytes) * 42.0);
  EXPECT_DOUBLE_EQ(aws->storage_cost(size_64kib, "STANDARD"), (65536.0 / kGiBBytes) * 77.0);

  // Copy transitions equal get_per_1000[from] + put_per_1000[to]
  for (const auto& tr : aws->transitions) {
    if (tr.kind == "copy") {
      const std::int64_t expected =
          aws->tiers.at(tr.from).get_per_1000 + aws->tiers.at(tr.to).put_per_1000;
      EXPECT_EQ(tr.per_1000, expected) << tr.from << "->" << tr.to;
    }
  }

  // Derived read/write per GiB
  EXPECT_DOUBLE_EQ(aws->read_per_gib("STANDARD"), 100.0);
  EXPECT_DOUBLE_EQ(aws->read_per_gib("COLD"), 1000.0);
  EXPECT_DOUBLE_EQ(aws->read_per_gib("GLACIER"), 3000.0);
  EXPECT_DOUBLE_EQ(aws->write_per_gib("STANDARD"), 150.0);
  EXPECT_DOUBLE_EQ(aws->write_per_gib("COLD"), 1500.0);
  EXPECT_DOUBLE_EQ(aws->write_per_gib("GLACIER"), 4125.0);

  // 1 GiB move costs
  const std::int64_t one_gib = std::int64_t{1024} * 1024 * 1024;
  EXPECT_DOUBLE_EQ(aws->move_cost(one_gib, "STANDARD", "COLD"), 1601.0);
  EXPECT_DOUBLE_EQ(aws->move_cost(one_gib, "STANDARD", "GLACIER"), 4227.0);
  EXPECT_DOUBLE_EQ(aws->move_cost(one_gib, "COLD", "GLACIER"), 5127.0);
  EXPECT_DOUBLE_EQ(aws->move_cost(one_gib, "GLACIER", "STANDARD"), 3151.5);

  // Payback table invariants
  const auto table = aws->payback_table();
  std::map<std::string, PaybackRow> lookup;
  for (const auto& row : table) {
    lookup[row.size_label + ":" + row.from_tier + "->" + row.to_tier] = row;
  }
  const auto& r64 = lookup.at("64 KiB:STANDARD->COLD");
  EXPECT_LT(r64.daily_saving, 0.0);
  EXPECT_TRUE(std::isinf(r64.payback_days));
  EXPECT_GT(r64.payback_days, 0.0);

  const auto& r1g = lookup.at("1 GiB:STANDARD->COLD");
  EXPECT_DOUBLE_EQ(r1g.move_cost, 1601.0);
  EXPECT_DOUBLE_EQ(r1g.daily_saving, 35.0);
  EXPECT_DOUBLE_EQ(r1g.payback_days, 1601.0 / 35.0);

  for (const std::string pair : {"STANDARD->COLD", "STANDARD->GLACIER", "COLD->GLACIER"}) {
    double prev = std::numeric_limits<double>::infinity();
    for (const std::string sz : {"1 MiB", "16 MiB", "128 MiB", "1 GiB", "16 GiB"}) {
      std::string key = sz;
      key += ':';
      key += pair;
      const auto& row = lookup.at(key);
      EXPECT_LE(row.payback_days, prev + 1e-9) << pair << " at " << sz;
      prev = row.payback_days;
    }
  }

  // Note example fixture loads with 2 tiers
  const auto note =
      load_cost_model(std::filesystem::path(TIERING_ALGO_FIXTURE_DIR) / "cost.note-example.json");
  ASSERT_TRUE(note.has_value()) << note.error().message;
  EXPECT_EQ(note->tiers.size(), 2U);
}

TEST(Cost, MatchesGoGoldenBitForBit) {
  const auto aws =
      load_cost_model(std::filesystem::path(TIERING_ALGO_EXAMPLE_DIR) / "cost.aws-us-east-1.json");
  const auto note =
      load_cost_model(std::filesystem::path(TIERING_ALGO_FIXTURE_DIR) / "cost.note-example.json");
  ASSERT_TRUE(aws.has_value());
  ASSERT_TRUE(note.has_value());

  std::map<std::string, const CostModel*> models{{"aws", &*aws}, {"note", &*note}};
  std::map<std::string, std::vector<PaybackRow>> tables{{"aws", aws->payback_table()},
                                                        {"note", note->payback_table()}};
  std::map<std::string, std::size_t> pb_index{{"aws", 0}, {"note", 0}};

  const std::filesystem::path golden =
      std::filesystem::path(TIERING_ALGO_FIXTURE_DIR) / "go_cost_golden.txt";
  std::ifstream in(golden);
  ASSERT_TRUE(in.is_open()) << golden;

  std::string line;
  std::map<std::string, std::size_t> kind_counts;
  while (std::getline(in, line)) {
    std::istringstream iss(line);
    std::string kind;
    std::string label;
    ASSERT_TRUE(iss >> kind >> label) << line;
    const CostModel& cm = *models.at(label);
    if (kind == "rw") {
      std::string tier;
      std::string r_hex;
      std::string w_hex;
      ASSERT_TRUE(iss >> tier >> r_hex >> w_hex) << line;
      EXPECT_EQ(double_bits(cm.read_per_gib(tier)), std::stoull(r_hex, nullptr, 16)) << line;
      EXPECT_EQ(double_bits(cm.write_per_gib(tier)), std::stoull(w_hex, nullptr, 16)) << line;
    } else if (kind == "st") {
      std::int64_t sz = 0;
      std::string tier;
      std::string hex;
      ASSERT_TRUE(iss >> sz >> tier >> hex) << line;
      EXPECT_EQ(double_bits(cm.storage_cost(sz, tier)), std::stoull(hex, nullptr, 16)) << line;
    } else if (kind == "ac") {
      std::int64_t sz = 0;
      std::string tier;
      std::uint32_t count = 0;
      std::string ac_hex;
      std::string dc_hex;
      ASSERT_TRUE(iss >> sz >> tier >> count >> ac_hex >> dc_hex) << line;
      EXPECT_EQ(double_bits(cm.access_cost(sz, tier, count)), std::stoull(ac_hex, nullptr, 16))
          << line;
      EXPECT_EQ(double_bits(cm.day_cost(sz, tier, count)), std::stoull(dc_hex, nullptr, 16))
          << line;
    } else if (kind == "mv") {
      std::int64_t sz = 0;
      std::string from;
      std::string to;
      std::string hex;
      ASSERT_TRUE(iss >> sz >> from >> to >> hex) << line;
      EXPECT_EQ(double_bits(cm.move_cost(sz, from, to)), std::stoull(hex, nullptr, 16)) << line;
    } else if (kind == "pb") {
      std::int64_t sz = 0;
      std::string size_label;
      std::string from;
      std::string to;
      std::string mv_hex;
      std::string mpg_hex;
      std::string sav_hex;
      std::string pb_hex;
      ASSERT_TRUE(iss >> sz >> std::quoted(size_label) >> from >> to >> mv_hex >> mpg_hex >>
                  sav_hex >> pb_hex)
          << line;
      const auto idx = pb_index.at(label)++;
      ASSERT_LT(idx, tables.at(label).size());
      const auto& row = tables.at(label)[idx];
      EXPECT_EQ(row.size_bytes, sz) << line;
      EXPECT_EQ(row.size_label, size_label) << line;
      EXPECT_EQ(row.from_tier, from) << line;
      EXPECT_EQ(row.to_tier, to) << line;
      EXPECT_EQ(double_bits(row.move_cost), std::stoull(mv_hex, nullptr, 16)) << line;
      EXPECT_EQ(double_bits(row.move_cost_per_gib), std::stoull(mpg_hex, nullptr, 16)) << line;
      EXPECT_EQ(double_bits(row.daily_saving), std::stoull(sav_hex, nullptr, 16)) << line;
      EXPECT_EQ(double_bits(row.payback_days), std::stoull(pb_hex, nullptr, 16)) << line;
    } else {
      FAIL() << "unknown golden record: " << line;
    }
    ++kind_counts[kind];
  }
  EXPECT_EQ(kind_counts["rw"], 5U);
  EXPECT_EQ(kind_counts["st"], 95U);
  EXPECT_EQ(kind_counts["ac"], 475U);
  EXPECT_EQ(kind_counts["mv"], 247U);
  EXPECT_EQ(kind_counts["pb"], 24U);
  EXPECT_EQ(pb_index.at("aws"), tables.at("aws").size());
  EXPECT_EQ(pb_index.at("note"), tables.at("note").size());
}

TEST(Cost, ValidatesAgainstPolicyTiers) {
  const auto aws =
      load_cost_model(std::filesystem::path(TIERING_ALGO_EXAMPLE_DIR) / "cost.aws-us-east-1.json");
  ASSERT_TRUE(aws.has_value());
  const Policy pol =
      load_test_policy(std::filesystem::path(TIERING_ALGO_EXAMPLE_DIR) / "base_policy.json");

  EXPECT_TRUE(validate_against_policy(*aws, pol).has_value());

  CostModel missing = *aws;
  missing.tiers.erase("GLACIER");
  const auto err_missing = validate_against_policy(missing, pol);
  ASSERT_FALSE(err_missing.has_value());
  EXPECT_NE(err_missing.error().message.find("GLACIER"), std::string::npos);

  CostModel extra = *aws;
  extra.tiers["ARCHIVE"] = extra.tiers.at("COLD");
  const auto err_extra = validate_against_policy(extra, pol);
  ASSERT_FALSE(err_extra.has_value());
  EXPECT_NE(err_extra.error().message.find("ARCHIVE"), std::string::npos);
}

}  // namespace
}  // namespace tiering::algo
