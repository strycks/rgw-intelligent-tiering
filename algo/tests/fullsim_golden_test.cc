// SPDX-License-Identifier: LGPL-2.1-or-later
#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <fstream>
#include <limits>
#include <map>
#include <nlohmann/json.hpp>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "fullsim_test_helpers.h"
#include "tiering/algo/aggregate.h"
#include "tiering/algo/artifact.h"
#include "tiering/algo/cost.h"
#include "tiering/algo/fullsim.h"
#include "tiering/algo/viterbi.h"
#include "tiering/policy.h"

namespace tiering::algo {
namespace {

using fullsim_test::double_bits;
using fullsim_test::example_path;
using fullsim_test::fixture_path;
using fullsim_test::load_aws_cost;
using fullsim_test::parse_hex_double;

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

std::map<std::string, std::int64_t> parse_int_map(const std::string& token) {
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

std::map<std::string, std::string> parse_str_map(const std::string& token) {
  std::map<std::string, std::string> out;
  if (token == "-") {
    return out;
  }
  std::stringstream ss(token);
  std::string item;
  while (std::getline(ss, item, ',')) {
    const auto eq = item.find('=');
    EXPECT_NE(eq, std::string::npos);
    out[item.substr(0, eq)] = item.substr(eq + 1);
  }
  return out;
}

std::vector<DayCount> parse_accesses(const std::string& token) {
  std::vector<DayCount> out;
  if (token == "-") {
    return out;
  }
  std::stringstream ss(token);
  std::string item;
  while (std::getline(ss, item, ',')) {
    const auto colon = item.find(':');
    EXPECT_NE(colon, std::string::npos);
    out.push_back(DayCount{
        .day = std::stoll(item.substr(0, colon)),
        .count = static_cast<std::uint32_t>(std::stoul(item.substr(colon + 1))),
    });
  }
  return out;
}

CostModel make_four_tier_cost() {
  std::ifstream in(example_path("cost.aws-us-east-1.json"));
  EXPECT_TRUE(in.is_open());
  nlohmann::json raw = nlohmann::json::parse(in);

  nlohmann::json deep = raw["tiers"]["GLACIER"];
  deep["storage_per_gib_day"] = 5;
  deep["get_per_1000"] = 5000;
  deep["put_per_1000"] = 5000;
  deep["latency_ms"] = 50;
  raw["tiers"]["DEEP_ARCHIVE"] = deep;

  raw["tiers"]["STANDARD"]["latency_ms"] = 10;
  raw["tiers"]["COLD"]["latency_ms"] = 25;
  raw["tiers"]["GLACIER"]["latency_ms"] = 40;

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

void expect_window_metrics_bits(const WindowMetrics& got, std::istringstream& ss,
                                std::string_view label) {
  std::string total_s;
  std::string storage_s;
  std::string access_s;
  std::string move_s;
  std::string eval_s;
  std::string cold_s;
  std::string lat_s;
  std::int64_t eval_jobs = 0;
  std::string trans_s;
  ASSERT_TRUE(static_cast<bool>(ss >> total_s >> storage_s >> access_s >> move_s >> eval_s >>
                                cold_s >> lat_s >> eval_jobs >> trans_s))
      << label;

  EXPECT_EQ(double_bits(got.total), double_bits(parse_hex_double(total_s))) << label << " total";
  EXPECT_EQ(double_bits(got.storage), double_bits(parse_hex_double(storage_s)))
      << label << " storage";
  EXPECT_EQ(double_bits(got.access), double_bits(parse_hex_double(access_s))) << label << " access";
  EXPECT_EQ(double_bits(got.move), double_bits(parse_hex_double(move_s))) << label << " move";
  EXPECT_EQ(double_bits(got.eval), double_bits(parse_hex_double(eval_s))) << label << " eval";
  EXPECT_EQ(double_bits(got.mean_latency_ms), double_bits(parse_hex_double(lat_s)))
      << label << " lat";
  EXPECT_EQ(got.eval_jobs, eval_jobs) << label << " eval_jobs";

  const std::vector<double> want_cold = parse_hex_list(cold_s);
  ASSERT_EQ(got.cold_access_ratio.size(), want_cold.size()) << label << " cold len";
  for (std::size_t i = 0; i < want_cold.size(); ++i) {
    EXPECT_EQ(double_bits(got.cold_access_ratio[i]), double_bits(want_cold[i]))
        << label << " cold[" << i << "]";
  }

  EXPECT_FALSE(got.tier_fraction.has_value()) << label << " tier_fraction must be null";
  EXPECT_EQ(got.transitions, std::optional{parse_int_map(trans_s)}) << label << " transitions";
}

TEST(FullSim, MatchesGoGoldenHexValuesAndViterbiLowerBound) {
  const CostModel cm3_base = load_aws_cost();
  const CostModel cm4_base = make_four_tier_cost();

  const std::vector<std::string> tiers2{"STANDARD", "COLD"};
  const std::vector<std::string> tiers3{"STANDARD", "COLD", "GLACIER"};
  const std::vector<std::string> tiers4{"STANDARD", "COLD", "GLACIER", "DEEP_ARCHIVE"};

  std::ifstream in(fixture_path("go_fullsim_golden.txt"));
  ASSERT_TRUE(in.is_open());

  struct GoldenCand {
    Candidate cand;
    std::string train_line;
    std::string test_line;
    std::string summary_line;
    std::vector<std::string> cls_lines;
  };

  int cases_checked = 0;
  int candidates_checked = 0;

  std::string line;
  auto process_case = [&](int cid, int n_tiers, const Dataset& ds, int expected_n_objs,
                          std::int64_t warmup, std::int64_t split_day, int i0,
                          const std::string& initial_sc, std::int64_t eval_per_job,
                          std::int64_t base_defer, std::int64_t base_horizon,
                          const std::map<std::string, std::string>& labels,
                          const std::vector<GoldenCand>& g_cands, int expected_n_cands) {
    ASSERT_EQ(ds.objects.size(), static_cast<std::size_t>(expected_n_objs))
        << "case " << cid << " object count";
    ASSERT_EQ(g_cands.size(), static_cast<std::size_t>(expected_n_cands))
        << "case " << cid << " candidate count";

    const std::vector<std::string>& tier_names =
        n_tiers == 2 ? tiers2 : (n_tiers == 3 ? tiers3 : tiers4);
    CostModel cm = n_tiers == 4 ? cm4_base : cm3_base;
    cm.evaluation.per_job = eval_per_job;

    Policy base_pol;
    base_pol.ewma_alpha = 0.5;
    base_pol.defer_days = base_defer;
    base_pol.max_eval_horizon_days = base_horizon;
    for (int t = 0; t < n_tiers; ++t) {
      base_pol.tiers.push_back(Tier{
          .storage_class = tier_names[static_cast<std::size_t>(t)],
          .also_matches = {},
          .min_score = t + 1 < n_tiers ? static_cast<double>(n_tiers - t) : 0.0,
      });
    }

    const SimulationConfig cfg{
        .cost_model = &cm,
        .base_policy = base_pol,
        .warmup_days = warmup,
        .split_day = split_day,
        .initial_tier = i0,
        .initial_storage_class = initial_sc,
        .labels = labels,
        .record_details = false,
    };

    std::vector<Candidate> cands;
    cands.reserve(g_cands.size());
    for (const auto& gc : g_cands) {
      cands.push_back(gc.cand);
    }

    const auto out = run_full_simulation(ds, cfg, cands);
    ASSERT_TRUE(out.has_value()) << "case " << cid << ": " << out.error().message;
    EXPECT_EQ(out->schema, kSchemaFullSimV1);
    ASSERT_EQ(out->candidates.size(), g_cands.size());

    int resolved_i0 = i0;
    if (resolved_i0 < 0 || resolved_i0 >= n_tiers) {
      resolved_i0 = tier_of(base_pol, initial_sc);
    } else if (!initial_sc.empty() && resolved_i0 == 0) {
      const int idx = tier_of(base_pol, initial_sc);
      if (idx > 0) {
        resolved_i0 = idx;
      }
    }

    // Viterbi overwrites duplicate counts on the same day, so sum per day for a valid bound.
    Dataset ds_summed;
    ds_summed.config = ds.config;
    ds_summed.objects.reserve(ds.objects.size());
    for (const Object& obj : ds.objects) {
      std::map<std::int64_t, std::uint64_t> by_day;
      for (const DayCount& acc : obj.accesses) {
        by_day[acc.day] += static_cast<std::uint64_t>(acc.count);
      }
      Object copy = obj;
      copy.accesses.clear();
      copy.accesses.reserve(by_day.size());
      for (const auto& [day, sum] : by_day) {
        ASSERT_LE(sum, static_cast<std::uint64_t>(std::numeric_limits<std::uint32_t>::max()));
        copy.accesses.push_back(DayCount{.day = day, .count = static_cast<std::uint32_t>(sum)});
      }
      ds_summed.objects.push_back(std::move(copy));
    }

    const std::int64_t end_day = ds.config.start_day + ds.config.n_days;
    const ViterbiResult opt_train = solve_dataset(
        ds_summed, cm, tier_names, ds.config.start_day + warmup, split_day, resolved_i0);
    const ViterbiResult opt_test =
        solve_dataset(ds_summed, cm, tier_names, split_day, end_day, resolved_i0);

    for (std::size_t ci = 0; ci < g_cands.size(); ++ci) {
      const std::string tag = "case " + std::to_string(cid) + " cand " + std::to_string(ci);
      const CandidateResult& got = out->candidates[ci];
      const GoldenCand& want = g_cands[ci];
      EXPECT_EQ(got.candidate, want.cand) << tag << " candidate";

      {
        std::istringstream ss(want.train_line);
        std::string kw;
        ss >> kw;
        expect_window_metrics_bits(got.train, ss, tag + " train");
      }
      {
        std::istringstream ss(want.test_line);
        std::string kw;
        ss >> kw;
        expect_window_metrics_bits(got.test, ss, tag + " test");
      }
      {
        std::istringstream ss(want.summary_line);
        std::string kw;
        std::int64_t recalc = 0;
        std::int64_t transition = 0;
        std::int64_t k0 = 0;
        std::int64_t too_small = 0;
        std::string frac_s;
        std::string trans_s;
        ASSERT_TRUE(static_cast<bool>(ss >> kw >> recalc >> transition >> k0 >> too_small >>
                                      frac_s >> trans_s));
        EXPECT_EQ(got.jobs_by_path.recalc, recalc) << tag << " recalc";
        EXPECT_EQ(got.jobs_by_path.transition, transition) << tag << " transition";
        EXPECT_EQ(got.jobs_by_path.k0, k0) << tag << " k0";
        EXPECT_EQ(got.jobs_by_path.too_small, too_small) << tag << " too_small";
        const std::vector<double> want_frac = parse_hex_list(frac_s);
        ASSERT_EQ(got.final_tier_fraction.size(), want_frac.size()) << tag;
        for (std::size_t t = 0; t < want_frac.size(); ++t) {
          EXPECT_EQ(double_bits(got.final_tier_fraction[t]), double_bits(want_frac[t]))
              << tag << " final_tier_fraction[" << t << "]";
        }
        EXPECT_EQ(got.transitions, parse_int_map(trans_s)) << tag << " transitions";
      }

      ASSERT_EQ(got.by_class.size(), want.cls_lines.size()) << tag << " by_class size";
      for (const std::string& cl : want.cls_lines) {
        const auto bar = cl.find('|');
        ASSERT_NE(bar, std::string::npos);
        std::istringstream left(cl.substr(0, bar));
        std::string kw;
        std::string cls_name;
        ASSERT_TRUE(static_cast<bool>(left >> kw >> cls_name));
        ASSERT_TRUE(got.by_class.contains(cls_name)) << tag << " missing class " << cls_name;
        const ClassWindowMetrics& cw = got.by_class.at(cls_name);
        std::string cls_train_label = tag;
        cls_train_label += " cls ";
        cls_train_label += cls_name;
        cls_train_label += " train";
        expect_window_metrics_bits(cw.train, left, cls_train_label);

        std::istringstream right(cl.substr(bar + 1));
        std::string cls_test_label = tag;
        cls_test_label += " cls ";
        cls_test_label += cls_name;
        cls_test_label += " test";
        expect_window_metrics_bits(cw.test, right, cls_test_label);
      }

      const double train_subtotal = (got.train.storage + got.train.access) + got.train.move;
      const double test_subtotal = (got.test.storage + got.test.access) + got.test.move;
      EXPECT_LE(opt_train.total_cost, got.train.total + 1e-9) << tag << " train OPT";
      EXPECT_LE(opt_train.total_cost, train_subtotal + 1e-9) << tag << " train subtotal OPT";
      EXPECT_LE(opt_test.total_cost, got.test.total + 1e-9) << tag << " test OPT";
      EXPECT_LE(opt_test.total_cost, test_subtotal + 1e-9) << tag << " test subtotal OPT";
      ++candidates_checked;
    }
    ++cases_checked;
  };

  bool in_case = false;
  int cid = 0;
  int n_tiers = 0;
  int expected_n_objs = 0;
  int expected_n_cands = 0;
  Dataset ds;
  std::int64_t warmup = 0;
  std::int64_t split_day = 0;
  int i0 = 0;
  std::string initial_sc;
  std::int64_t eval_per_job = 0;
  std::int64_t base_defer = 1;
  std::int64_t base_horizon = 10;
  std::map<std::string, std::string> labels;
  std::vector<GoldenCand> g_cands;

  auto flush = [&]() {
    if (in_case) {
      process_case(cid, n_tiers, ds, expected_n_objs, warmup, split_day, i0, initial_sc,
                   eval_per_job, base_defer, base_horizon, labels, g_cands, expected_n_cands);
      in_case = false;
    }
  };

  while (std::getline(in, line)) {
    if (line.empty() || line[0] == '#') {
      continue;
    }
    std::istringstream ss(line);
    std::string kw;
    ss >> kw;
    if (kw == "CASE") {
      flush();
      in_case = true;
      std::int64_t start_day = 0;
      std::int64_t n_days = 0;
      std::string labels_s;
      ASSERT_TRUE(static_cast<bool>(ss >> cid >> n_tiers >> start_day >> n_days >> warmup >>
                                    split_day >> i0 >> initial_sc >> eval_per_job >> base_defer >>
                                    base_horizon >> labels_s >> expected_n_objs >>
                                    expected_n_cands));
      if (initial_sc == "-") {
        initial_sc.clear();
      }
      labels = parse_str_map(labels_s);
      ds = Dataset{};
      ds.config = DatasetConfig{.start_day = start_day, .n_days = n_days};
      ds.objects.reserve(static_cast<std::size_t>(expected_n_objs));
      g_cands.clear();
      g_cands.reserve(static_cast<std::size_t>(expected_n_cands));
    } else if (kw == "OBJ") {
      Object obj;
      std::string cls_s;
      std::string acc_s;
      ASSERT_TRUE(static_cast<bool>(ss >> obj.id >> cls_s >> obj.create_day >> obj.end_day >>
                                    obj.size >> acc_s));
      obj.index = static_cast<std::int32_t>(ds.objects.size());
      if (cls_s != "-") {
        obj.label_class = cls_s;
      }
      obj.accesses = parse_accesses(acc_s);
      ds.objects.push_back(std::move(obj));
    } else if (kw == "CAND") {
      std::string alpha_s;
      std::string theta_s;
      std::int64_t min_size = 0;
      std::int64_t defer_d = 0;
      std::int64_t hor_d = 0;
      ASSERT_TRUE(static_cast<bool>(ss >> alpha_s >> theta_s >> min_size >> defer_d >> hor_d));
      g_cands.push_back(GoldenCand{
          .cand =
              Candidate{
                  .id = {},
                  .alpha = parse_hex_double(alpha_s),
                  .theta = parse_hex_list(theta_s),
                  .min_object_size_bytes = min_size,
                  .defer_days = defer_d,
                  .max_eval_horizon_days = hor_d,
                  .is_baseline = false,
              },
          .train_line = {},
          .test_line = {},
          .summary_line = {},
          .cls_lines = {},
      });
    } else if (kw == "TRAIN") {
      g_cands.back().train_line = line;
    } else if (kw == "TEST") {
      g_cands.back().test_line = line;
    } else if (kw == "SUMMARY") {
      g_cands.back().summary_line = line;
    } else if (kw == "CLS") {
      g_cands.back().cls_lines.push_back(line);
    }
  }
  flush();

  EXPECT_EQ(cases_checked, 240);
  EXPECT_GE(candidates_checked, 240);
}
}  // namespace
}  // namespace tiering::algo
