// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/algo/viterbi.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <nlohmann/json.hpp>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "temp_dir.h"
#include "tiering/algo/aggregate.h"
#include "tiering/algo/artifact.h"
#include "tiering/algo/config.h"
#include "tiering/algo/cost.h"
#include "tiering/strict_json.h"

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

std::vector<int> parse_path_csv(const std::string& token) {
  std::vector<int> out;
  std::stringstream ss(token);
  std::string item;
  while (std::getline(ss, item, ',')) {
    out.push_back(std::stoi(item));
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

CostModel make_equal_cost_model(std::int64_t storage, std::int64_t move_per_1000) {
  nlohmann::json raw = {
      {"schema", "rgw-tiering-algo/cost/v1"},
      {"example", true},
      {"source", "tie-test"},
      {"unit", "cu"},
      {"media", {{"m", {{"io_per_gib", 0}}}}},
      {"tiers",
       {
           {"A",
            {{"media", "m"},
             {"ec_k", 1},
             {"ec_m", 0},
             {"storage_per_gib_day", storage},
             {"get_per_1000", 0},
             {"put_per_1000", 0},
             {"min_billable_bytes", 0},
             {"latency_ms", 1}}},
           {"B",
            {{"media", "m"},
             {"ec_k", 1},
             {"ec_m", 0},
             {"storage_per_gib_day", storage},
             {"get_per_1000", 0},
             {"put_per_1000", 0},
             {"min_billable_bytes", 0},
             {"latency_ms", 1}}},
           {"C",
            {{"media", "m"},
             {"ec_k", 1},
             {"ec_m", 0},
             {"storage_per_gib_day", storage},
             {"get_per_1000", 0},
             {"put_per_1000", 0},
             {"min_billable_bytes", 0},
             {"latency_ms", 1}}},
       }},
      {"transitions",
       {
           {{"from", "A"}, {"to", "B"}, {"kind", "lifecycle"}, {"per_1000", move_per_1000}},
           {{"from", "A"}, {"to", "C"}, {"kind", "lifecycle"}, {"per_1000", move_per_1000}},
           {{"from", "B"}, {"to", "A"}, {"kind", "copy"}, {"per_1000", move_per_1000}},
           {{"from", "B"}, {"to", "C"}, {"kind", "lifecycle"}, {"per_1000", move_per_1000}},
           {{"from", "C"}, {"to", "A"}, {"kind", "copy"}, {"per_1000", move_per_1000}},
           {{"from", "C"}, {"to", "B"}, {"kind", "copy"}, {"per_1000", move_per_1000}},
       }},
      {"evaluation", {{"per_job", 0}}},
  };
  const auto parsed = parse_cost_model(raw.dump());
  EXPECT_TRUE(parsed.has_value()) << (parsed ? "" : parsed.error().message);
  return *parsed;
}

TEST(Viterbi, MatchesNoteExampleTableAndPath) {
  const CostModel cm = load_cost_or_fail(fixture_path("cost.note-example.json"));
  constexpr std::int64_t kOneGiB = std::int64_t{1024} * 1024 * 1024;
  const Object obj{
      .id = "note_obj",
      .label_class = {},
      .create_day = 0,
      .end_day = 4,
      .size = kOneGiB,
      .accesses = {{.day = 0, .count = 3}},
  };
  const std::vector<std::string> tiers{"HOT", "COLD"};
  const auto [res, path] = solve_object_path(obj, cm, tiers, 0, 4, 0, false);

  const std::vector<std::pair<double, double>> expected_dp{
      {3.0, 18.0},
      {6.0, 9.0},
      {9.0, 10.0},
      {12.0, 11.0},
  };
  ASSERT_EQ(res.steps.size(), 4U);
  for (std::size_t d = 0; d < 4; ++d) {
    EXPECT_NEAR(res.steps[d].costs[0], expected_dp[d].first, 1e-9);
    EXPECT_NEAR(res.steps[d].costs[1], expected_dp[d].second, 1e-9);
  }
  EXPECT_NEAR(res.total_cost, 11.0, 1e-9);
  const std::vector<int> expected_path{0, 1, 1, 1};
  EXPECT_EQ(path, expected_path);

  const ViterbiObjectResult summary = solve_object(obj, cm, tiers, 0, 4, 0, false);
  EXPECT_NEAR(summary.total_cost, res.total_cost, 1e-9);
}

TEST(Viterbi, MatchesNoteExampleCutAtDayTwo) {
  const CostModel cm = load_cost_or_fail(fixture_path("cost.note-example.json"));
  constexpr std::int64_t kOneGiB = std::int64_t{1024} * 1024 * 1024;
  const Object obj{
      .id = "note_obj",
      .label_class = {},
      .create_day = 0,
      .end_day = 4,
      .size = kOneGiB,
      .accesses = {{.day = 0, .count = 3}},
  };
  const std::vector<std::string> tiers{"HOT", "COLD"};
  const auto [res, path] = solve_object_path(obj, cm, tiers, 0, 2, 0, false);

  EXPECT_NEAR(res.total_cost, 6.0, 1e-9);
  const std::vector<int> expected_path{0, 0};
  EXPECT_EQ(path, expected_path);

  const ViterbiObjectResult summary = solve_object(obj, cm, tiers, 0, 2, 0, false);
  EXPECT_NEAR(summary.total_cost, res.total_cost, 1e-9);
}

TEST(Viterbi, MatchesBruteForceEnumerationForSmallTrace) {
  const CostModel cm = load_cost_or_fail(example_path("cost.aws-us-east-1.json"));
  const std::vector<std::string> tiers{"STANDARD", "COLD", "GLACIER"};
  constexpr int kNumDays = 5;
  constexpr std::int64_t kOneMiB = std::int64_t{1024} * 1024;

  const Object obj{
      .id = "test_obj",
      .label_class = {},
      .create_day = 0,
      .end_day = kNumDays,
      .size = kOneMiB,
      .accesses =
          {
              {.day = 0, .count = 10},
              {.day = 1, .count = 1},
              {.day = 2, .count = 0},
              {.day = 3, .count = 2},
              {.day = 4, .count = 0},
          },
  };

  const ViterbiObjectResult vit = solve_object(obj, cm, tiers, 0, kNumDays, 0, false);

  double min_brute = std::numeric_limits<double>::infinity();
  std::function<void(int, std::string_view, double)> recurse =
      [&](int day_idx, std::string_view prev_tier, double current_cost) {
        if (day_idx == kNumDays) {
          min_brute = std::min(min_brute, current_cost);
          return;
        }
        std::uint32_t y = 0;
        for (const auto& a : obj.accesses) {
          if (a.day == day_idx) {
            y = a.count;
          }
        }
        for (const auto& t_name : tiers) {
          const double mv = cm.move_cost(kOneMiB, prev_tier, t_name);
          const double dc = cm.day_cost(kOneMiB, t_name, y);
          recurse(day_idx + 1, t_name, current_cost + mv + dc);
        }
      };

  recurse(0, "STANDARD", 0.0);
  EXPECT_NEAR(vit.total_cost, min_brute, 1e-9);
}

TEST(Viterbi, FreeStartIsNoWorseThanPaidStartMidLife) {
  const CostModel cm = load_cost_or_fail(example_path("cost.aws-us-east-1.json"));
  const std::vector<std::string> tiers{"STANDARD", "COLD", "GLACIER"};
  constexpr std::int64_t kOneMiB = std::int64_t{1024} * 1024;

  const Object obj{
      .id = "mid_life_obj",
      .label_class = {},
      .create_day = 0,
      .end_day = 20,
      .size = kOneMiB,
      .accesses =
          {
              {.day = 10, .count = 5},
              {.day = 12, .count = 1},
          },
  };

  const ViterbiObjectResult opt_free = solve_object(obj, cm, tiers, 10, 15, 0, true);
  const ViterbiObjectResult opt_fixed = solve_object(obj, cm, tiers, 10, 15, 0, false);
  EXPECT_LE(opt_free.total_cost, opt_fixed.total_cost + 1e-9);
}

TEST(Viterbi, HandlesWarmupFreeAndPaidStartsAndSuperadditivity) {
  const CostModel cm = load_cost_or_fail(example_path("cost.aws-us-east-1.json"));
  const std::vector<std::string> tiers{"STANDARD", "COLD", "GLACIER"};
  constexpr std::int64_t kOneMiB = std::int64_t{1024} * 1024;

  const Object obj_old{
      .id = "old_obj",
      .label_class = {},
      .create_day = 0,
      .end_day = 15,
      .size = kOneMiB,
      .accesses = {{.day = 5, .count = 1}},
  };
  const Object obj_new{
      .id = "new_obj",
      .label_class = {},
      .create_day = 4,
      .end_day = 15,
      .size = kOneMiB,
      .accesses = {{.day = 6, .count = 1}},
  };

  const Dataset ds{
      .objects = {obj_old, obj_new},
      .config = {.start_day = 0, .n_days = 15},
      .meta = {},
  };

  constexpr std::int64_t kTrainStart = 3;
  constexpr std::int64_t kSplit = 10;
  constexpr std::int64_t kEnd = 15;

  const ViterbiResult train_opt = solve_dataset(ds, cm, tiers, kTrainStart, kSplit, 0);
  const ViterbiResult test_opt = solve_dataset(ds, cm, tiers, kSplit, kEnd, 0);
  const ViterbiResult full_opt = solve_dataset(ds, cm, tiers, kTrainStart, kEnd, 0);

  const ViterbiObjectResult old_free =
      solve_object(obj_old, cm, tiers, kTrainStart, kSplit, 0, true);
  const ViterbiObjectResult old_fixed =
      solve_object(obj_old, cm, tiers, kTrainStart, kSplit, 0, false);
  EXPECT_LE(old_free.total_cost, old_fixed.total_cost + 1e-9);

  // Verify solve_dataset gives a paid start to an object created inside the window.
  const CostModel note_cm = load_cost_or_fail(fixture_path("cost.note-example.json"));
  const std::vector<std::string> note_tiers{"HOT", "COLD"};
  const Object silent_new{
      .id = "silent_new",
      .label_class = {},
      .create_day = 2,
      .end_day = 6,
      .size = std::int64_t{1024} * 1024 * 1024,
      .accesses = {},
  };
  const Dataset only_new{
      .objects = {silent_new},
      .config = {.start_day = 0, .n_days = 6},
      .meta = {},
  };
  const ViterbiResult new_ds_opt = solve_dataset(only_new, note_cm, note_tiers, 0, 6, 0);
  const ViterbiObjectResult new_free = solve_object(silent_new, note_cm, note_tiers, 0, 6, 0, true);
  const ViterbiObjectResult new_fixed =
      solve_object(silent_new, note_cm, note_tiers, 0, 6, 0, false);
  EXPECT_EQ(double_bits(new_ds_opt.total_cost), double_bits(new_fixed.total_cost));
  EXPECT_LT(new_free.total_cost, new_fixed.total_cost);

  double causal_cost = 0.0;
  causal_cost += cm.day_cost(kOneMiB, "COLD", 0) * 6 + cm.day_cost(kOneMiB, "COLD", 1);
  causal_cost += cm.day_cost(kOneMiB, "STANDARD", 0) * 5 + cm.day_cost(kOneMiB, "STANDARD", 1);
  EXPECT_LE(train_opt.total_cost, causal_cost + 1e-9);

  EXPECT_GE(full_opt.total_cost + 1e-9, train_opt.total_cost + test_opt.total_cost);
}

TEST(Viterbi, SummaryMatchesTracebackBitForBitOnRandomObjects) {
  const CostModel cm3 = load_cost_or_fail(example_path("cost.aws-us-east-1.json"));
  const CostModel cm4 = make_four_tier_aws_cost();

  const std::vector<std::string> tiers2{"STANDARD", "COLD"};
  const std::vector<std::string> tiers3{"STANDARD", "COLD", "GLACIER"};
  const std::vector<std::string> tiers4{"STANDARD", "COLD", "GLACIER", "DEEP_ARCHIVE"};

  std::mt19937_64 rng(2026042);
  std::map<std::size_t, int> tier_counts;

  for (int i = 0; i < 100; ++i) {
    const auto* tiers = &tiers4;
    const CostModel* cm = &cm4;
    if (i < 34) {
      tiers = &tiers2;
      cm = &cm3;
    } else if (i < 67) {
      tiers = &tiers3;
      cm = &cm3;
    }
    const std::size_t n_tiers = tiers->size();
    ++tier_counts[n_tiers];

    const auto c = static_cast<std::int64_t>(rng() % 5);
    const auto lifespan = static_cast<std::int64_t>(1 + (rng() % 15));
    const std::int64_t e = c + lifespan;
    const auto size = static_cast<std::int64_t>(1024 * (10 + (rng() % 1000)));

    std::vector<DayCount> accesses;
    for (std::int64_t d = c; d < e; ++d) {
      if (static_cast<double>(rng() % 1000) < 300.0) {
        accesses.push_back(
            DayCount{.day = d, .count = static_cast<std::uint32_t>(1 + (rng() % 10))});
      }
    }

    const Object obj{
        .id = "rand_obj_" + std::to_string(i),
        .label_class = {},
        .create_day = c,
        .end_day = e,
        .size = size,
        .accesses = std::move(accesses),
    };

    const auto window_start = static_cast<std::int64_t>(rng() % 6);
    const std::int64_t window_end = window_start + static_cast<std::int64_t>(1 + (rng() % 20));
    const int i0 = static_cast<int>(rng() % n_tiers);
    const bool free_start = (rng() % 2) == 1;

    const ViterbiObjectResult res_sum =
        solve_object(obj, *cm, *tiers, window_start, window_end, i0, free_start);
    const auto [res_path, path] =
        solve_object_path(obj, *cm, *tiers, window_start, window_end, i0, free_start);

    EXPECT_EQ(double_bits(res_sum.total_cost), double_bits(res_path.total_cost));
    EXPECT_EQ(double_bits(res_sum.storage_cost), double_bits(res_path.storage_cost));
    EXPECT_EQ(double_bits(res_sum.access_cost), double_bits(res_path.access_cost));
    EXPECT_EQ(double_bits(res_sum.move_cost), double_bits(res_path.move_cost));
    EXPECT_EQ(res_sum.transitions, res_path.transitions);

    const std::int64_t act_start = std::max(window_start, obj.create_day);
    const std::int64_t act_end = std::min(window_end, obj.end_day);
    const std::size_t expected_len =
        act_start < act_end ? static_cast<std::size_t>(act_end - act_start) : 0U;
    EXPECT_EQ(path.size(), expected_len);
  }

  for (const std::size_t t : {2U, 3U, 4U}) {
    EXPECT_GE(tier_counts[t], 30);
  }
}

TEST(Viterbi, BreaksTiesTowardLowestTierIndex) {
  const CostModel cm = make_equal_cost_model(10, 0);
  constexpr std::int64_t kOneGiB = std::int64_t{1024} * 1024 * 1024;
  const std::vector<std::string> tiers{"A", "B", "C"};
  const Object obj{
      .id = "tie_obj",
      .label_class = {},
      .create_day = 0,
      .end_day = 3,
      .size = kOneGiB,
      .accesses = {},
  };

  const auto [res, path] = solve_object_path(obj, cm, tiers, 0, 3, 0, true);
  const std::vector<int> expected_path{0, 0, 0};
  EXPECT_EQ(path, expected_path);
  ASSERT_EQ(res.steps.size(), 3U);
  for (std::size_t d = 1; d < 3; ++d) {
    for (std::size_t t = 0; t < 3; ++t) {
      EXPECT_EQ(res.steps[d].prev[t], 0);
    }
  }
  EXPECT_EQ(res.transitions, 0);

  const ViterbiObjectResult sum = solve_object(obj, cm, tiers, 0, 3, 0, true);
  EXPECT_EQ(sum.transitions, 0);
}

TEST(Viterbi, HandlesNonOverlappingAndInvalidInitialTierAndUnsortedAccesses) {
  const CostModel cm = load_cost_or_fail(fixture_path("cost.note-example.json"));
  constexpr std::int64_t kOneGiB = std::int64_t{1024} * 1024 * 1024;
  const std::vector<std::string> tiers{"HOT", "COLD"};
  const Object obj{
      .id = "unsorted",
      .label_class = {},
      .create_day = 0,
      .end_day = 4,
      .size = kOneGiB,
      .accesses = {{.day = 2, .count = 5}, {.day = 0, .count = 1}, {.day = 0, .count = 3}},
  };

  // Non-overlapping window
  EXPECT_EQ(solve_object(obj, cm, tiers, 4, 8, 0, false).total_cost, 0.0);
  EXPECT_TRUE(solve_object_path(obj, cm, tiers, 4, 8, 0, false).second.empty());

  // Invalid initial tier index
  EXPECT_EQ(solve_object(obj, cm, tiers, 0, 4, -1, false).total_cost, 0.0);
  EXPECT_EQ(solve_object(obj, cm, tiers, 0, 4, 2, false).total_cost, 0.0);

  // Unsorted with duplicate day 0 (last value 3 wins, matching map semantics)
  const Object sorted_equiv{
      .id = "sorted",
      .label_class = {},
      .create_day = 0,
      .end_day = 4,
      .size = kOneGiB,
      .accesses = {{.day = 0, .count = 3}, {.day = 2, .count = 5}},
  };
  const ViterbiObjectResult a = solve_object(obj, cm, tiers, 0, 4, 0, false);
  const ViterbiObjectResult b = solve_object(sorted_equiv, cm, tiers, 0, 4, 0, false);
  EXPECT_EQ(double_bits(a.total_cost), double_bits(b.total_cost));
  EXPECT_EQ(double_bits(a.access_cost), double_bits(b.access_cost));
}

TEST(Viterbi, MatchesGoGoldenHexValuesAcross240Datasets) {
  const CostModel cm3 = load_cost_or_fail(example_path("cost.aws-us-east-1.json"));
  const CostModel cm4 = make_four_tier_aws_cost();

  const std::vector<std::string> tiers2{"STANDARD", "COLD"};
  const std::vector<std::string> tiers3{"STANDARD", "COLD", "GLACIER"};
  const std::vector<std::string> tiers4{"STANDARD", "COLD", "GLACIER", "DEEP_ARCHIVE"};

  std::ifstream in(fixture_path("go_viterbi_golden.txt"));
  ASSERT_TRUE(in.is_open());

  std::string line;
  int cases_checked = 0;
  int ds_rows_checked = 0;
  int obj_rows_checked = 0;

  Dataset ds;
  Windows windows;
  int i0 = 0;
  const std::vector<std::string>* active_tiers = &tiers2;
  const CostModel* active_cm = &cm3;
  std::optional<OPTData> summary;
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
      ss >> cur_case >> n_tiers >> windows.train_start >> windows.split >> windows.end >> i0 >>
          n_objs;
      ds = Dataset{};
      ds.objects.reserve(static_cast<std::size_t>(n_objs));
      summary.reset();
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
      int n_acc = 0;
      ss >> obj.create_day >> obj.end_day >> obj.size >> n_acc;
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
    } else if (tag == "DS") {
      if (!summary.has_value()) {
        auto res = compute_opt_summary(ds, *active_cm, *active_tiers, i0,
                                       (*active_tiers)[static_cast<std::size_t>(i0)], windows);
        ASSERT_TRUE(res.has_value()) << res.error().message;
        summary = std::move(*res);
      }
      std::string win_name;
      std::string total_s;
      std::string storage_s;
      std::string access_s;
      std::string move_s;
      std::int64_t want_trans = 0;
      ss >> win_name >> total_s >> storage_s >> access_s >> move_s >> want_trans;

      const OPTMetric* got = &summary->full;
      if (win_name == "train") {
        got = &summary->train;
      } else if (win_name == "test") {
        got = &summary->test;
      }
      EXPECT_EQ(double_bits(got->total), double_bits(parse_hex_double(total_s)))
          << "case " << cur_case << " " << win_name << " total";
      EXPECT_EQ(double_bits(got->storage), double_bits(parse_hex_double(storage_s)))
          << "case " << cur_case << " " << win_name << " storage";
      EXPECT_EQ(double_bits(got->access), double_bits(parse_hex_double(access_s)))
          << "case " << cur_case << " " << win_name << " access";
      EXPECT_EQ(double_bits(got->move), double_bits(parse_hex_double(move_s)))
          << "case " << cur_case << " " << win_name << " move";
      EXPECT_EQ(got->transitions, want_trans)
          << "case " << cur_case << " " << win_name << " transitions";
      ++ds_rows_checked;
    } else if (tag == "OBJRES") {
      std::size_t obj_idx = 0;
      std::string win_name;
      int free_flag = 0;
      std::string mode;
      std::string total_s;
      std::string storage_s;
      std::string access_s;
      std::string move_s;
      std::int64_t want_trans = 0;
      ss >> obj_idx >> win_name >> free_flag >> mode >> total_s >> storage_s >> access_s >>
          move_s >> want_trans;
      const bool free_start = free_flag != 0;
      if (mode == "sum") {
        const ViterbiObjectResult got =
            solve_object(ds.objects[obj_idx], *active_cm, *active_tiers, windows.train_start,
                         windows.end, i0, free_start);
        EXPECT_EQ(double_bits(got.total_cost), double_bits(parse_hex_double(total_s)))
            << "case " << cur_case << " sum total";
        EXPECT_EQ(double_bits(got.storage_cost), double_bits(parse_hex_double(storage_s)))
            << "case " << cur_case << " sum storage";
        EXPECT_EQ(double_bits(got.access_cost), double_bits(parse_hex_double(access_s)))
            << "case " << cur_case << " sum access";
        EXPECT_EQ(double_bits(got.move_cost), double_bits(parse_hex_double(move_s)))
            << "case " << cur_case << " sum move";
        EXPECT_EQ(got.transitions, want_trans) << "case " << cur_case << " sum trans";
      } else {
        const auto [got, path] =
            solve_object_path(ds.objects[obj_idx], *active_cm, *active_tiers, windows.train_start,
                              windows.end, i0, free_start);
        EXPECT_EQ(double_bits(got.total_cost), double_bits(parse_hex_double(total_s)))
            << "case " << cur_case << " path total";
        EXPECT_EQ(double_bits(got.storage_cost), double_bits(parse_hex_double(storage_s)))
            << "case " << cur_case << " path storage";
        EXPECT_EQ(double_bits(got.access_cost), double_bits(parse_hex_double(access_s)))
            << "case " << cur_case << " path access";
        EXPECT_EQ(double_bits(got.move_cost), double_bits(parse_hex_double(move_s)))
            << "case " << cur_case << " path move";
        EXPECT_EQ(got.transitions, want_trans) << "case " << cur_case << " path trans";
        std::string path_csv;
        if (ss >> path_csv) {
          EXPECT_EQ(path, parse_path_csv(path_csv)) << "case " << cur_case << " path";
        } else {
          EXPECT_TRUE(path.empty()) << "case " << cur_case << " expected empty path";
        }
      }
      ++obj_rows_checked;
    }
  }

  EXPECT_EQ(cases_checked, 240);
  EXPECT_EQ(ds_rows_checked, 240 * 3);
  EXPECT_EQ(obj_rows_checked, 240 * 4);
}

TEST(Viterbi, ComputeSummaryWritesOptJsonFile) {
  const CostModel cm = load_cost_or_fail(fixture_path("cost.note-example.json"));
  constexpr std::int64_t kOneGiB = std::int64_t{1024} * 1024 * 1024;
  const Dataset ds{
      .objects = {Object{
          .id = "note_obj",
          .label_class = {},
          .create_day = 0,
          .end_day = 4,
          .size = kOneGiB,
          .accesses = {{.day = 0, .count = 3}},
      }},
      .config = {.start_day = 0, .n_days = 4},
      .meta = {},
  };
  const std::vector<std::string> tiers{"HOT", "COLD"};
  const Windows windows{.start = 0, .train_start = 0, .split = 2, .end = 4};
  const TempDir tmp("viterbi");
  const std::filesystem::path out_file = tmp.path() / "opt.json";

  const auto summary = compute_opt_summary(ds, cm, tiers, 0, "HOT", windows, out_file);
  ASSERT_TRUE(summary.has_value()) << summary.error().message;
  EXPECT_EQ(summary->schema, kSchemaOptV2);
  EXPECT_NEAR(summary->train.total, 6.0, 1e-9);
  EXPECT_NEAR(summary->full.total, 11.0, 1e-9);

  std::ifstream in(out_file);
  ASSERT_TRUE(in.is_open());
  const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  const auto doc = parse_strict_json(text);
  ASSERT_TRUE(doc.has_value()) << doc.error().message;
  EXPECT_EQ((*doc)["schema"], kSchemaOptV2);
  EXPECT_EQ((*doc)["initial_tier"], "HOT");
  EXPECT_NEAR((*doc)["train"]["total"].get<double>(), 6.0, 1e-9);
  EXPECT_NEAR((*doc)["full"]["total"].get<double>(), 11.0, 1e-9);
}

}  // namespace
}  // namespace tiering::algo
