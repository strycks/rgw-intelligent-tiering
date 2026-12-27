// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/algo/recency.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <nlohmann/json.hpp>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tiering/algo/aggregate.h"
#include "tiering/algo/artifact.h"
#include "tiering/algo/config.h"
#include "tiering/algo/cost.h"
#include "tiering/algo/viterbi.h"

namespace tiering::algo {
namespace {

std::filesystem::path fixture_path(std::string_view name) {
  return std::filesystem::path(TIERING_ALGO_FIXTURE_DIR) / name;
}

std::filesystem::path example_path(std::string_view name) {
  return std::filesystem::path(TIERING_ALGO_EXAMPLE_DIR) / name;
}

std::uint64_t double_bits(double v) noexcept { return std::bit_cast<std::uint64_t>(v); }

double parse_hex_double(const std::string& token) {
  char* end = nullptr;
  const double value = std::strtod(token.c_str(), &end);
  EXPECT_NE(end, token.c_str()) << "failed to parse hex double: " << token;
  EXPECT_EQ(*end, '\0') << "trailing chars in hex double: " << token;
  return value;
}

std::vector<double> parse_hex_list(const std::string& token) {
  std::vector<double> out;
  if (token == "-") {
    return out;
  }
  std::stringstream ss(token);
  std::string item;
  while (std::getline(ss, item, ',')) {
    out.push_back(parse_hex_double(item));
  }
  return out;
}

std::vector<std::int64_t> parse_i64_list(const std::string& token) {
  std::vector<std::int64_t> out;
  std::stringstream ss(token);
  std::string item;
  while (std::getline(ss, item, ',')) {
    out.push_back(std::stoll(item));
  }
  return out;
}

std::map<std::string, std::int64_t> parse_trans_map(const std::string& token) {
  std::map<std::string, std::int64_t> out;
  if (token == "-") {
    return out;
  }
  std::stringstream ss(token);
  std::string item;
  while (std::getline(ss, item, ',')) {
    const auto eq = item.find('=');
    EXPECT_NE(eq, std::string::npos);
    out[item.substr(0, eq)] = std::stoll(item.substr(eq + 1));
  }
  return out;
}

CostModel load_cost_or_fail(const std::filesystem::path& path) {
  const auto res = load_cost_model(path);
  EXPECT_TRUE(res.has_value()) << (res ? "" : res.error().message);
  return *res;
}

CostModel make_four_tier_aws_cost() {
  std::ifstream in(example_path("cost.aws-us-east-1.json"));
  EXPECT_TRUE(in.is_open());
  nlohmann::json raw = nlohmann::json::parse(in);

  nlohmann::json deep = raw["tiers"]["GLACIER"];
  deep["storage_per_gib_day"] = 5;
  deep["get_per_1000"] = 5000;
  deep["put_per_1000"] = 5000;
  deep["latency_ms"] = 50;
  raw["tiers"]["DEEP_ARCHIVE"] = deep;

  for (const std::string t : {"STANDARD", "COLD", "GLACIER"}) {
    raw["transitions"].push_back({
        {"from", t},
        {"to", "DEEP_ARCHIVE"},
        {"kind", "lifecycle"},
        {"per_1000", 3000},
    });
    raw["transitions"].push_back({
        {"from", "DEEP_ARCHIVE"},
        {"to", t},
        {"kind", "copy"},
        {"per_1000", 2000},
    });
  }

  const auto parsed = parse_cost_model(raw.dump());
  EXPECT_TRUE(parsed.has_value()) << (parsed ? "" : parsed.error().message);
  return *parsed;
}

CostModel build_test_cost_model() {
  nlohmann::json raw = {
      {"schema", std::string(kExpectedCostSchema)},
      {"example", true},
      {"source", "test"},
      {"unit", "cu"},
      {"media", {{"hdd", {{"io_per_gib", 100}}}}},
      {"tiers",
       {
           {"A",
            {{"media", "hdd"},
             {"ec_k", 4},
             {"ec_m", 2},
             {"storage_per_gib_day", 300},
             {"get_per_1000", 5},
             {"put_per_1000", 10},
             {"min_billable_bytes", 0},
             {"latency_ms", 10}}},
           {"B",
            {{"media", "hdd"},
             {"ec_k", 4},
             {"ec_m", 2},
             {"storage_per_gib_day", 200},
             {"get_per_1000", 10},
             {"put_per_1000", 10},
             {"min_billable_bytes", 0},
             {"latency_ms", 20}}},
           {"C",
            {{"media", "hdd"},
             {"ec_k", 4},
             {"ec_m", 2},
             {"storage_per_gib_day", 100},
             {"get_per_1000", 20},
             {"put_per_1000", 10},
             {"min_billable_bytes", 0},
             {"latency_ms", 50}}},
       }},
      {"transitions",
       {
           {{"from", "A"}, {"to", "B"}, {"kind", "lifecycle"}, {"per_1000", 20}},
           {{"from", "A"}, {"to", "C"}, {"kind", "lifecycle"}, {"per_1000", 30}},
           {{"from", "B"}, {"to", "A"}, {"kind", "copy"}, {"per_1000", 10}},
           {{"from", "B"}, {"to", "C"}, {"kind", "lifecycle"}, {"per_1000", 25}},
           {{"from", "C"}, {"to", "A"}, {"kind", "copy"}, {"per_1000", 15}},
           {{"from", "C"}, {"to", "B"}, {"kind", "copy"}, {"per_1000", 12}},
       }},
      {"evaluation", {{"per_job", 0}}},
  };
  const auto parsed = parse_cost_model(raw.dump());
  EXPECT_TRUE(parsed.has_value()) << (parsed ? "" : parsed.error().message);
  return *parsed;
}

bool close_rel(double a, double b, double tol) {
  const double diff = std::abs(a - b);
  if (diff <= tol) {
    return true;
  }
  const double denom = std::max(std::abs(a), std::abs(b));
  return diff / denom <= tol;
}

void check_window_exact(const WindowMetrics& got, const std::string& total_s,
                        const std::string& storage_s, const std::string& access_s,
                        const std::string& move_s, const std::string& cold_s,
                        const std::string& lat_s, const std::string& trans_s,
                        std::string_view label) {
  EXPECT_EQ(double_bits(got.total), double_bits(parse_hex_double(total_s))) << label << " total";
  EXPECT_EQ(double_bits(got.storage), double_bits(parse_hex_double(storage_s)))
      << label << " storage";
  EXPECT_EQ(double_bits(got.access), double_bits(parse_hex_double(access_s))) << label << " access";
  EXPECT_EQ(double_bits(got.move), double_bits(parse_hex_double(move_s))) << label << " move";
  const std::vector<double> want_cold = parse_hex_list(cold_s);
  ASSERT_EQ(got.cold_access_ratio.size(), want_cold.size()) << label << " cold len";
  for (std::size_t i = 0; i < want_cold.size(); ++i) {
    EXPECT_EQ(double_bits(got.cold_access_ratio[i]), double_bits(want_cold[i]))
        << label << " cold[" << i << "]";
  }
  EXPECT_EQ(double_bits(got.mean_latency_ms), double_bits(parse_hex_double(lat_s)))
      << label << " lat";
  EXPECT_EQ(got.transitions, std::optional{parse_trans_map(trans_s)}) << label << " transitions";
  EXPECT_FALSE(got.tier_fraction.has_value());
  EXPECT_FALSE(got.ratio_to_opt.has_value());
}

TEST(Recency, ReplaysDemotionAndNextDayPromotion) {
  const CostModel cm = build_test_cost_model();
  const std::vector<std::string> tiers{"A", "B", "C"};
  constexpr std::int64_t kSize = 1048576;

  const Dataset ds{
      .objects =
          {
              Object{
                  .id = "obj1",
                  .index = 0,
                  .label_class = "test",
                  .create_day = 0,
                  .end_day = 12,
                  .size = kSize,
                  .accesses = {{.day = 0, .count = 1}, {.day = 6, .count = 2}},
              },
          },
      .config = {.start_day = 0, .n_days = 12},
      .meta = {},
  };

  const RecencyConfig cfg{.idle_days = {3, 5}, .min_object_size_bytes = 0};
  const Windows w{.start = 0, .train_start = 0, .split = 6, .end = 12};

  const auto res = run_recency(ds, cm, tiers, 0, cfg, w);
  ASSERT_TRUE(res.has_value()) << res.error().message;

  const std::map<std::string, std::int64_t> want_train_trans{{"A->B", 1}, {"B->C", 1}};
  const std::map<std::string, std::int64_t> want_test_trans{{"C->A", 1}, {"A->B", 1}, {"B->C", 1}};
  const std::map<std::string, std::int64_t> want_total_trans{{"A->B", 2}, {"B->C", 2}, {"C->A", 1}};
  EXPECT_EQ(res->train.transitions, std::optional{want_train_trans});
  EXPECT_EQ(res->test.transitions, std::optional{want_test_trans});
  EXPECT_EQ(res->transitions, want_total_trans);

  const double want_train_storage = 3 * cm.storage_cost(kSize, "A") +
                                    2 * cm.storage_cost(kSize, "B") + cm.storage_cost(kSize, "C");
  EXPECT_TRUE(close_rel(res->train.storage, want_train_storage, 1e-9));

  const double want_test_storage = cm.storage_cost(kSize, "C") + 2 * cm.storage_cost(kSize, "A") +
                                   2 * cm.storage_cost(kSize, "B") + cm.storage_cost(kSize, "C");
  EXPECT_TRUE(close_rel(res->test.storage, want_test_storage, 1e-9));

  const double want_train_access = cm.access_cost(kSize, "A", 1);
  const double want_test_access = cm.access_cost(kSize, "C", 2);
  EXPECT_TRUE(close_rel(res->train.access, want_train_access, 1e-9));
  EXPECT_TRUE(close_rel(res->test.access, want_test_access, 1e-9));

  const double want_train_move = cm.move_cost(kSize, "A", "B") + cm.move_cost(kSize, "B", "C");
  const double want_test_move =
      cm.move_cost(kSize, "C", "A") + cm.move_cost(kSize, "A", "B") + cm.move_cost(kSize, "B", "C");
  EXPECT_TRUE(close_rel(res->train.move, want_train_move, 1e-9));
  EXPECT_TRUE(close_rel(res->test.move, want_test_move, 1e-9));
  EXPECT_TRUE(
      close_rel(res->train.total, want_train_storage + want_train_access + want_train_move, 1e-9));
  EXPECT_TRUE(
      close_rel(res->test.total, want_test_storage + want_test_access + want_test_move, 1e-9));

  const std::vector<double> want_train_cold{0.0, 0.0};
  const std::vector<double> want_test_cold{1.0, 1.0};
  const std::vector<double> want_final_frac{0.0, 0.0, 1.0};
  EXPECT_EQ(res->train.cold_access_ratio, want_train_cold);
  EXPECT_EQ(res->test.cold_access_ratio, want_test_cold);
  EXPECT_EQ(res->final_tier_fraction, want_final_frac);
}

TEST(Recency, NeverMovesObjectsBelowMinObjectSize) {
  const CostModel cm = build_test_cost_model();
  const std::vector<std::string> tiers{"A", "B", "C"};
  constexpr std::int64_t kSize = 1048576;

  const Dataset ds{
      .objects =
          {
              Object{
                  .id = "obj1",
                  .index = 0,
                  .label_class = "test",
                  .create_day = 0,
                  .end_day = 12,
                  .size = kSize,
                  .accesses = {{.day = 0, .count = 1}, {.day = 6, .count = 2}},
              },
          },
      .config = {.start_day = 0, .n_days = 12},
      .meta = {},
  };
  const Windows w{.start = 0, .train_start = 0, .split = 6, .end = 12};

  // Case 1: min_object_size_bytes = size + 1 -> never moves
  const RecencyConfig cfg1{.idle_days = {3, 5}, .min_object_size_bytes = kSize + 1};
  const auto res1 = run_recency(ds, cm, tiers, 0, cfg1, w);
  ASSERT_TRUE(res1.has_value()) << res1.error().message;
  EXPECT_TRUE(res1->transitions.empty());
  const std::map<std::string, std::int64_t> empty_trans;
  EXPECT_EQ(res1->train.transitions, std::optional{empty_trans});
  EXPECT_EQ(res1->test.transitions, std::optional{empty_trans});
  const std::vector<double> want_final1{1.0, 0.0, 0.0};
  EXPECT_EQ(res1->final_tier_fraction, want_final1);
  EXPECT_TRUE(close_rel(res1->train.storage, 6 * cm.storage_cost(kSize, "A"), 1e-9));
  EXPECT_TRUE(close_rel(res1->test.storage, 6 * cm.storage_cost(kSize, "A"), 1e-9));
  EXPECT_TRUE(close_rel(res1->train.access, cm.access_cost(kSize, "A", 1), 1e-9));
  EXPECT_TRUE(close_rel(res1->test.access, cm.access_cost(kSize, "A", 2), 1e-9));

  // Case 2: min_object_size_bytes == size -> moves normally
  const RecencyConfig cfg2{.idle_days = {3, 5}, .min_object_size_bytes = kSize};
  const auto res2 = run_recency(ds, cm, tiers, 0, cfg2, w);
  ASSERT_TRUE(res2.has_value()) << res2.error().message;
  const std::map<std::string, std::int64_t> want_total_trans{{"A->B", 2}, {"B->C", 2}, {"C->A", 1}};
  EXPECT_EQ(res2->transitions, want_total_trans);
  const std::vector<double> want_final2{0.0, 0.0, 1.0};
  EXPECT_EQ(res2->final_tier_fraction, want_final2);
}

TEST(Recency, ValidatesConfigParameters) {
  EXPECT_TRUE(validate_recency_config(
                  RecencyConfig{.idle_days = {30, 90}, .min_object_size_bytes = 131072}, 3)
                  .has_value());
  EXPECT_TRUE(
      validate_recency_config(RecencyConfig{.idle_days = {2}, .min_object_size_bytes = 0}, 2)
          .has_value());

  struct InvalidCase {
    std::string_view name;
    RecencyConfig cfg;
    int n_tiers;
  };

  const std::vector<InvalidCase> invalids{
      {"wrong_length_short", {.idle_days = {30}, .min_object_size_bytes = 0}, 3},
      {"wrong_length_long", {.idle_days = {30, 60, 90}, .min_object_size_bytes = 0}, 3},
      {"not_strictly_increasing_equal", {.idle_days = {30, 30}, .min_object_size_bytes = 0}, 3},
      {"not_strictly_increasing_decreasing",
       {.idle_days = {90, 30}, .min_object_size_bytes = 0},
       3},
      {"element_1", {.idle_days = {1, 90}, .min_object_size_bytes = 0}, 3},
      {"element_0", {.idle_days = {0, 90}, .min_object_size_bytes = 0}, 3},
      {"element_negative", {.idle_days = {-5, 90}, .min_object_size_bytes = 0}, 3},
      {"element_36501", {.idle_days = {30, 36501}, .min_object_size_bytes = 0}, 3},
      {"min_size_negative", {.idle_days = {30, 90}, .min_object_size_bytes = -1}, 3},
      {"too_few_tiers", {.idle_days = {}, .min_object_size_bytes = 0}, 1},
  };
  for (const auto& tc : invalids) {
    EXPECT_FALSE(validate_recency_config(tc.cfg, tc.n_tiers).has_value()) << tc.name;
  }
}

TEST(Recency, MatchesGoGoldenHexValuesAndViterbiLowerBound) {
  const CostModel cm3 = load_cost_or_fail(example_path("cost.aws-us-east-1.json"));
  const CostModel cm4 = make_four_tier_aws_cost();

  const std::vector<std::string> tiers2{"STANDARD", "COLD"};
  const std::vector<std::string> tiers3{"STANDARD", "COLD", "GLACIER"};
  const std::vector<std::string> tiers4{"STANDARD", "COLD", "GLACIER", "DEEP_ARCHIVE"};

  std::ifstream in(fixture_path("go_recency_golden.txt"));
  ASSERT_TRUE(in.is_open());

  std::string line;
  int cases_checked = 0;
  Dataset ds;
  Windows w;
  RecencyConfig cfg;
  int i0 = 0;
  const std::vector<std::string>* active_tiers = &tiers2;
  const CostModel* active_cm = &cm3;
  std::optional<RecencyResult> res;
  int cur_case = -1;

  while (std::getline(in, line)) {
    if (line.empty() || line[0] == '#') {
      continue;
    }
    std::istringstream ss(line);
    std::string tag;
    ss >> tag;

    if (tag == "CASE") {
      int n_tiers = 0;
      int n_objs = 0;
      std::string idle_csv;
      ss >> cur_case >> n_tiers >> w.train_start >> w.split >> w.end >> i0 >>
          cfg.min_object_size_bytes >> n_objs >> idle_csv;
      cfg.idle_days = parse_i64_list(idle_csv);
      ds = Dataset{};
      ds.objects.reserve(static_cast<std::size_t>(n_objs));
      res.reset();
      if (n_tiers == 2) {
        active_tiers = &tiers2;
        active_cm = &cm3;
      } else if (n_tiers == 3) {
        active_tiers = &tiers3;
        active_cm = &cm3;
      } else {
        ASSERT_EQ(n_tiers, 4);
        active_tiers = &tiers4;
        active_cm = &cm4;
      }
      ++cases_checked;
    } else if (tag == "OBJ") {
      Object obj;
      std::string cls;
      int n_acc = 0;
      ss >> obj.create_day >> obj.end_day >> obj.size >> cls >> n_acc;
      obj.label_class = cls == "<empty>" ? "" : cls;
      for (int i = 0; i < n_acc; ++i) {
        std::string pair;
        ss >> pair;
        const auto colon = pair.find(':');
        ASSERT_NE(colon, std::string::npos);
        obj.accesses.push_back(DayCount{
            .day = std::stoll(pair.substr(0, colon)),
            .count = static_cast<std::uint32_t>(std::stoul(pair.substr(colon + 1))),
        });
      }
      ds.objects.push_back(std::move(obj));
    } else if (tag == "RES") {
      if (!res.has_value()) {
        auto r = run_recency(ds, *active_cm, *active_tiers, i0, cfg, w);
        ASSERT_TRUE(r.has_value()) << r.error().message;
        res = std::move(*r);

        const ViterbiResult opt_train =
            solve_dataset(ds, *active_cm, *active_tiers, w.train_start, w.split, i0);
        const ViterbiResult opt_test =
            solve_dataset(ds, *active_cm, *active_tiers, w.split, w.end, i0);
        EXPECT_LE(opt_train.total_cost, res->train.total + 1e-9) << "case " << cur_case;
        EXPECT_LE(opt_test.total_cost, res->test.total + 1e-9) << "case " << cur_case;
      }
      std::string win_label;
      std::string total_s;
      std::string storage_s;
      std::string access_s;
      std::string move_s;
      std::string cold_s;
      std::string lat_s;
      std::string trans_s;
      ss >> win_label >> total_s >> storage_s >> access_s >> move_s >> cold_s >> lat_s >> trans_s;
      const WindowMetrics& got = win_label == "train" ? res->train : res->test;
      check_window_exact(got, total_s, storage_s, access_s, move_s, cold_s, lat_s, trans_s,
                         "case " + std::to_string(cur_case) + " " + win_label);
    } else if (tag == "TOTAL") {
      std::string trans_s;
      std::string frac_s;
      ss >> trans_s >> frac_s;
      EXPECT_EQ(res->transitions, parse_trans_map(trans_s))
          << "case " << cur_case << " total trans";
      const std::vector<double> want_frac = parse_hex_list(frac_s);
      ASSERT_EQ(res->final_tier_fraction.size(), want_frac.size());
      for (std::size_t i = 0; i < want_frac.size(); ++i) {
        EXPECT_EQ(double_bits(res->final_tier_fraction[i]), double_bits(want_frac[i]))
            << "case " << cur_case << " final_frac[" << i << "]";
      }
    } else if (tag == "CLS") {
      std::string cls;
      std::string win_label;
      std::string total_s;
      std::string storage_s;
      std::string access_s;
      std::string move_s;
      std::string cold_s;
      std::string lat_s;
      std::string trans_s;
      ss >> cls >> win_label >> total_s >> storage_s >> access_s >> move_s >> cold_s >> lat_s >>
          trans_s;
      const auto it = res->by_class.find(cls);
      ASSERT_NE(it, res->by_class.end()) << "case " << cur_case << " missing class " << cls;
      const WindowMetrics& got = win_label == "train" ? it->second.train : it->second.test;
      check_window_exact(got, total_s, storage_s, access_s, move_s, cold_s, lat_s, trans_s,
                         std::format("case {} cls {} {}", cur_case, cls, win_label));
    }
  }

  EXPECT_EQ(cases_checked, 240);
}

}  // namespace
}  // namespace tiering::algo
