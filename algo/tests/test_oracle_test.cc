// SPDX-License-Identifier: LGPL-2.1-or-later
#include "test_oracle.h"

#include <gtest/gtest.h>

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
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

TEST(TestOracle, MatchesGoGoldenHexValuesAndViterbiLowerBound) {
  const CostModel cm3 = load_cost_or_fail(example_path("cost.aws-us-east-1.json"));
  const CostModel cm4 = make_four_tier_aws_cost();

  const std::vector<std::string> tiers2{"STANDARD", "COLD"};
  const std::vector<std::string> tiers3{"STANDARD", "COLD", "GLACIER"};
  const std::vector<std::string> tiers4{"STANDARD", "COLD", "GLACIER", "DEEP_ARCHIVE"};

  std::ifstream in(fixture_path("go_oracle_golden.txt"));
  ASSERT_TRUE(in.is_open());

  std::string line;
  int cases_checked = 0;
  int cur_case = -1;
  std::int64_t win_start = 0;
  std::int64_t win_end = 0;
  int i0 = 0;
  std::int64_t min_size = 0;
  double alpha = 0.0;
  std::vector<double> theta;
  Dataset ds;
  const std::vector<std::string>* active_tiers = &tiers2;
  const CostModel* active_cm = &cm3;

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
      std::string alpha_s;
      std::string theta_s;
      ss >> cur_case >> n_tiers >> win_start >> win_end >> i0 >> min_size >> alpha_s >> theta_s >>
          n_objs;
      alpha = parse_hex_double(alpha_s);
      theta = parse_hex_list(theta_s);
      ds = Dataset{};
      ds.objects.reserve(static_cast<std::size_t>(n_objs));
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
    } else if (tag == "WM") {
      std::string total_s;
      std::string storage_s;
      std::string access_s;
      std::string move_s;
      std::string cold_s;
      std::string lat_s;
      std::string frac_s;
      std::string trans_s;
      ss >> total_s >> storage_s >> access_s >> move_s >> cold_s >> lat_s >> frac_s >> trans_s;

      const auto wm = simulate_window_oracle(ds, *active_cm, *active_tiers, i0, alpha, theta,
                                             min_size, win_start, win_end);
      ASSERT_TRUE(wm.has_value()) << "case " << cur_case << ": " << wm.error().message;

      EXPECT_EQ(double_bits(wm->total), double_bits(parse_hex_double(total_s)))
          << "case " << cur_case << " total";
      EXPECT_EQ(double_bits(wm->storage), double_bits(parse_hex_double(storage_s)))
          << "case " << cur_case << " storage";
      EXPECT_EQ(double_bits(wm->access), double_bits(parse_hex_double(access_s)))
          << "case " << cur_case << " access";
      EXPECT_EQ(double_bits(wm->move), double_bits(parse_hex_double(move_s)))
          << "case " << cur_case << " move";
      EXPECT_EQ(double_bits(wm->mean_latency_ms), double_bits(parse_hex_double(lat_s)))
          << "case " << cur_case << " lat";

      const std::vector<double> want_cold = parse_hex_list(cold_s);
      ASSERT_EQ(wm->cold_access_ratio.size(), want_cold.size());
      for (std::size_t i = 0; i < want_cold.size(); ++i) {
        EXPECT_EQ(double_bits(wm->cold_access_ratio[i]), double_bits(want_cold[i]))
            << "case " << cur_case << " cold[" << i << "]";
      }

      const std::vector<double> want_frac = parse_hex_list(frac_s);
      EXPECT_EQ(wm->tier_fraction, std::optional{want_frac})
          << "case " << cur_case << " tier_fraction";
      EXPECT_EQ(wm->transitions, std::optional{parse_trans_map(trans_s)})
          << "case " << cur_case << " transitions";

      const ViterbiResult opt =
          solve_dataset(ds, *active_cm, *active_tiers, win_start, win_end, i0);
      EXPECT_LE(opt.total_cost, wm->total + 1e-9) << "case " << cur_case;
    }
  }

  EXPECT_EQ(cases_checked, 240);
}

TEST(TestOracle, RejectsInvalidInputs) {
  const CostModel cm = load_cost_or_fail(fixture_path("cost.note-example.json"));
  const Dataset ds{};
  const std::vector<std::string> one_tier{"HOT"};
  const std::vector<std::string> two_tiers{"HOT", "COLD"};
  const std::vector<double> theta{1.0};

  EXPECT_FALSE(simulate_window_oracle(ds, cm, one_tier, 0, 0.5, theta, 0, 0, 4).has_value());
  EXPECT_FALSE(simulate_window_oracle(ds, cm, two_tiers, -1, 0.5, theta, 0, 0, 4).has_value());
  EXPECT_FALSE(simulate_window_oracle(ds, cm, two_tiers, 2, 0.5, theta, 0, 0, 4).has_value());
}

}  // namespace
}  // namespace tiering::algo
