// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/algo/report.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <bit>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <ios>
#include <limits>
#include <map>
#include <nlohmann/json.hpp>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "artifact_test_helpers.h"
#include "report_internal.h"
#include "temp_dir.h"
#include "tiering/algo/aggregate.h"
#include "tiering/algo/artifact.h"
#include "tiering/algo/config.h"
#include "tiering/algo/cost.h"
#include "tiering/algo/gen.h"
#include "tiering/algo/trace.h"
#include "tiering/file_io.h"
#include "tiering/policy.h"
#include "tiering/policy_json.h"
#include "tiering/strict_json.h"

namespace tiering::algo {
namespace {

using artifact_test::fixture_path;
using ::testing::HasSubstr;

constexpr std::string_view kDummySha =
    "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";

void write_text(const std::filesystem::path& path, std::string_view content) {
  std::filesystem::create_directories(path.parent_path());
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  ASSERT_TRUE(out.is_open()) << path;
  out.write(content.data(), static_cast<std::streamsize>(content.size()));
  ASSERT_TRUE(out.good()) << path;
}

std::string read_text(const std::filesystem::path& path) {
  const auto res = read_file(path);
  EXPECT_TRUE(res.has_value()) << path << ": " << res.error().message;
  return res.value_or("");
}

WindowMetrics make_wm(double total, std::vector<double> cold, double storage = 0.0,
                      double access = 0.0, double move = 0.0) {
  WindowMetrics wm;
  wm.total = total;
  wm.storage = storage;
  wm.access = access;
  wm.move = move;
  wm.cold_access_ratio = std::move(cold);
  return wm;
}

WindowMetrics make_wm_a(double total, std::vector<double> cold, std::vector<double> tier_frac) {
  WindowMetrics wm;
  wm.total = total;
  wm.cold_access_ratio = std::move(cold);
  wm.tier_fraction = std::move(tier_frac);
  return wm;
}

// Builds a complete, valid two-category run directory mirroring Go's report test fixture.
void create_run_dir_fixture(const std::filesystem::path& dir, bool cost_example) {
  const auto inputs = dir / "inputs";
  std::filesystem::create_directories(inputs);
  const auto exp_path = inputs / "exp.json";
  const auto cost_path = inputs / "cost.json";
  const auto pol_path = inputs / "policy.json";
  const auto trace_path = inputs / "trace.csv.gz";
  const auto meta_path = inputs / "trace.meta.json";

  write_text(cost_path, R"({"schema":"rgw-tiering-algo/cost/v1"})");
  const std::string pol_json =
      R"({"ewma_alpha":0.5,"tiers":[{"storage_class":"STANDARD","also_matches":[],)"
      R"("min_score":1},{"storage_class":"COLD","also_matches":[],"min_score":0}],)"
      R"("min_object_size_bytes":0,"defer_days":3,"max_eval_horizon_days":180})";
  write_text(pol_path, pol_json);
  write_text(trace_path, "dummy_trace_data");
  write_text(meta_path, R"({"n_days":20})");

  const std::string exp_json = std::string(R"({"schema":"rgw-tiering-algo/experiment/v3",)") +
                               R"("trace":")" + trace_path.string() + R"(","cost":")" +
                               cost_path.string() + R"(","base_policy":")" + pol_path.string() +
                               R"(","size_categories":[{"name":"4KiB","size_bytes":4096},)" +
                               R"({"name":"1GiB","size_bytes":1073741824}],"warmup_days":2,)" +
                               R"("train_fraction":0.6,"objective":{"minimize":"total_cost",)" +
                               R"("constraints":[]},"alpha_grid":[0.1,0.5],"refine_rounds":0,)" +
                               R"("refine_top":2,"refine_points":5,"theta_grid":{"min":0.01,)" +
                               R"("max":10,"rel_step":0.1,"max_points":50},"k_per_alpha":2,)" +
                               R"("top_k":5,"cd":{"restarts":1,"max_rounds":1,"seed":42},)" +
                               R"("workers":1,"max_objects":1000,"max_records":10000})";
  write_text(exp_path, exp_json);

  ManifestData manifest;
  manifest.schema = std::string(kSchemaManifestV4);
  manifest.run_id = "20261008T120000Z";
  manifest.simulator_revision = "unknown";
  manifest.vcs_modified = true;
  manifest.compiler = "GNU 13.3.0";
  manifest.tiers = {"STANDARD", "COLD"};
  manifest.base_defer_days = 3;
  manifest.base_max_eval_horizon_days = 180;
  manifest.experiment_resolved = exp_json;
  for (const auto& [name, p] :
       std::vector<std::pair<std::string, std::filesystem::path>>{{"trace_meta", meta_path},
                                                                  {"experiment", exp_path},
                                                                  {"trace", trace_path},
                                                                  {"cost", cost_path},
                                                                  {"base_policy", pol_path}}) {
    const auto h = file_sha256(p);
    ASSERT_TRUE(h.has_value());
    manifest.inputs.emplace(
        name, ManifestInputItem{.path = p.string(), .sha256 = h.value_or(std::string(kDummySha))});
  }
  manifest.cost_source = "AWS S3 pricing";
  manifest.cost_unit = "cu";
  manifest.cost_unit_note = "cents per month";
  manifest.cost_example = cost_example;
  ASSERT_TRUE(write_artifact(dir / "manifest.json", manifest).has_value());

  const OPTWindows win{.train_start = 2, .split = 14, .end = 20};
  TraceSummaryData ts;
  ts.schema = std::string(kSchemaTraceSummaryV2);
  ts.n_objects = 100;
  ts.n_days = 20;
  ts.windows = win;
  ts.total_accesses = 600;
  ts.accesses_by_window = AccessesByWindow{.warmup = 50, .train = 350, .test = 200};
  ts.class_counts = {{"steady", 40}, {"decay", 60}};
  ts.accesses_by_class = {{"steady", 200}, {"decay", 400}};
  ts.put_only_objects = 10;
  ts.max_daily_count = 15;
  ASSERT_TRUE(write_artifact(dir / "trace_summary.json", ts).has_value());

  PaybackData pb;
  pb.schema = std::string(kSchemaPaybackV2);
  pb.rows = {
      PaybackArtifactRow{.category = "4KiB",
                         .size_bytes = 4096,
                         .from = "STANDARD",
                         .to = "COLD",
                         .move_cost = 0.001,
                         .move_cost_per_gib = 0.262144,
                         .saving_per_day = 0.0001,
                         .payback_days = 10.0},
      PaybackArtifactRow{.category = "1GiB",
                         .size_bytes = 1073741824,
                         .from = "STANDARD",
                         .to = "COLD",
                         .move_cost = 1.6,
                         .move_cost_per_gib = 1.6,
                         .saving_per_day = 0.035,
                         .payback_days = 45.71},
  };
  ASSERT_TRUE(write_artifact(dir / "payback.json", pb).has_value());

  const auto write_cat = [&](const std::string& name, std::int64_t size, double scale) {
    const auto cdir = dir / "categories" / name;
    const Category cat{.name = name, .size_bytes = size};
    OPTData opt;
    opt.schema = std::string(kSchemaOptV3);
    opt.category = cat;
    opt.tiers = {"STANDARD", "COLD"};
    opt.initial_tier = "STANDARD";
    opt.windows = win;
    opt.train = OPTMetric{.total = 125.75 * scale,
                          .storage = 100.5 * scale,
                          .access = 20.25 * scale,
                          .move = 5.0 * scale,
                          .transitions = 0};
    opt.test = OPTMetric{.total = 62.875 * scale,
                         .storage = 50.25 * scale,
                         .access = 10.125 * scale,
                         .move = 2.5 * scale,
                         .transitions = 0};
    opt.full = OPTMetric{.total = 188.625 * scale,
                         .storage = 150.75 * scale,
                         .access = 30.375 * scale,
                         .move = 7.5 * scale,
                         .transitions = 0};
    ASSERT_TRUE(write_artifact(cdir / "opt.json", opt).has_value());

    CandidateA cand_a;
    cand_a.id = format_candidate_id(0.5, std::vector<double>{1.0}, 0);
    cand_a.alpha = 0.5;
    cand_a.theta = {1.0};
    cand_a.feasible = true;
    cand_a.train = make_wm_a(130.0, {0.1}, {0.8, 0.2});
    cand_a.test = make_wm_a(65.0, {0.1}, {0.8, 0.2});

    SweepData sw;
    sw.schema = std::string(kSchemaSweepV3);
    sw.category = cat;
    sw.tiers = {"STANDARD", "COLD"};
    sw.initial_tier = "STANDARD";
    sw.windows = win;
    sw.theta_grid = ThetaGridArtifact{.min = 0.01,
                                      .max = 10.0,
                                      .rel_step = 0.1,
                                      .max_points = 50,
                                      .extra = std::nullopt,
                                      .values = {0.01, 0.1, 1.0, 10.0}};
    AlphaArtifact alpha_art;
    alpha_art.alpha = 0.5;
    alpha_art.source = "coarse";
    alpha_art.n_candidates = 4;
    alpha_art.kept = {cand_a};
    alpha_art.best_unconstrained = cand_a;
    alpha_art.theta_star_id = cand_a.id;
    sw.alphas = {alpha_art};
    sw.top_k = {cand_a};
    ASSERT_TRUE(write_artifact(cdir / "sweep.json", sw).has_value());

    CandidateB chosen;
    chosen.id = cand_a.id;
    chosen.alpha = 0.5;
    chosen.theta = {1.0};
    chosen.feasible = true;
    chosen.train = make_wm(132.5 * scale, {0.1}, 100.0, 30.0, 2.5);
    chosen.test = make_wm(66.25 * scale, {0.1}, 50.0, 15.0, 1.25);
    chosen.layer_a = LayerAMetrics{.train = cand_a.train, .test = cand_a.test};
    chosen.jobs_by_path = {{"recalc", 1}};

    CandidateB base;
    base.id = format_candidate_id(0.5, std::vector<double>{0.25}, 0);
    base.alpha = 0.5;
    base.theta = {0.25};
    base.is_baseline = true;
    base.feasible = true;
    base.train = make_wm(150.0 * scale, {0.1});
    base.test = make_wm(75.0 * scale, {0.1});
    base.layer_a = LayerAMetrics{.train = cand_a.train, .test = cand_a.test};
    base.jobs_by_path = {{"recalc", 1}};

    FullData full;
    full.schema = std::string(kSchemaFullV3);
    full.category = cat;
    full.tiers = {"STANDARD", "COLD"};
    full.initial_tier = "STANDARD";
    full.windows = win;
    full.candidates = {chosen, base};
    ASSERT_TRUE(write_artifact(cdir / "full.json", full).has_value());

    ProposalData prop;
    prop.schema = std::string(kSchemaProposalV2);
    prop.category = cat;
    prop.status = "FEASIBLE";
    prop.chosen_id = chosen.id;
    prop.chosen = chosen;
    prop.baseline_id = base.id;
    prop.pareto = {chosen.id};
    prop.stability = StabilityStats{.k = 2, .spearman = 1.0};
    prop.chosen_gap = ChosenGap{.train_total = chosen.train.total, .test_total = chosen.test.total};
    ASSERT_TRUE(write_artifact(cdir / "proposal.json", prop).has_value());

    Policy pol;
    pol.ewma_alpha = 0.5;
    pol.tiers = {Tier{.storage_class = "STANDARD", .also_matches = {}, .min_score = 1.0},
                 Tier{.storage_class = "COLD", .also_matches = {}, .min_score = 0.0}};
    pol.defer_days = 3;
    pol.max_eval_horizon_days = 180;
    const auto pol_encoded = report_detail::encode_policy_json(pol);
    ASSERT_TRUE(pol_encoded.has_value());
    write_text(cdir / "proposed_policy.json", pol_encoded.value_or(""));
  };

  write_cat("4KiB", 4096, 1.0);
  write_cat("1GiB", 1073741824, 10.0);

  const auto check = generate_markdown_report(dir);
  ASSERT_TRUE(check.has_value()) << check.error().message;
}

TEST(Report, FmtFloatG6MatchesGoGoldenVectors) {
  std::ifstream in(fixture_path("go_fmt_g6_golden.txt"));
  ASSERT_TRUE(in.is_open());
  std::string line;
  std::size_t count = 0;
  while (std::getline(in, line)) {
    if (line.empty() || line[0] == '#') {
      continue;
    }
    std::istringstream ss(line);
    std::uint64_t bits = 0;
    std::string expected;
    ASSERT_TRUE(ss >> std::hex >> bits >> expected) << line;
    EXPECT_EQ(report_detail::fmt_float_g6(std::bit_cast<double>(bits)), expected) << line;
    ++count;
  }
  EXPECT_GT(count, 90U);
  EXPECT_EQ(report_detail::fmt_float_g6(std::numeric_limits<double>::quiet_NaN()), "-");
  EXPECT_EQ(report_detail::fmt_float_g6(std::numeric_limits<double>::infinity()), "-");
  EXPECT_EQ(report_detail::fmt_float_g6(-std::numeric_limits<double>::infinity()), "-");
}

TEST(Report, GoldenRunsMatchGoReportPaybackProposalAndSummaryByteForByte) {
  for (const std::string_view run_name : {"2tier_infeasible", "3tier_recency", "4tier_recency"}) {
    const std::filesystem::path src =
        std::filesystem::path(TIERING_ALGO_FIXTURE_DIR) / "report_runs" / run_name;
    TempDir tmp("report_golden_" + std::string(run_name));
    const auto run_copy = tmp.path() / "run";
    std::filesystem::create_directories(run_copy);
    for (const std::string_view item :
         {"manifest.json", "payback.json", "trace_summary.json", "categories"}) {
      std::filesystem::copy(src / item, run_copy / item, std::filesystem::copy_options::recursive);
    }

    // 1. Report matches Go byte-for-byte (with manifest v4 Compiler line).
    const auto report_res = generate_markdown_report(run_copy);
    ASSERT_TRUE(report_res.has_value()) << run_name << ": " << report_res.error().message;
    EXPECT_EQ(report_res.value_or(""), read_text(src / "report.md")) << run_name;

    // 2. Payback matches Go byte-for-byte.
    const auto manifest = read_artifact<ManifestData>(src / "manifest.json", kSchemaManifestV4);
    ASSERT_TRUE(manifest.has_value()) << run_name;
    const auto res_exp = resolved_experiment(manifest.value_or(ManifestData{}));
    ASSERT_TRUE(res_exp.has_value()) << run_name;
    const auto cm = load_cost_model(src / "inputs" / "cost.json");
    ASSERT_TRUE(cm.has_value()) << run_name;
    const auto pb =
        generate_payback_data(cm.value_or(CostModel{}), manifest.value_or(ManifestData{}).tiers,
                              res_exp.value_or(Experiment{}).size_categories);
    const auto pb_json = encode_artifact(pb);
    ASSERT_TRUE(pb_json.has_value()) << run_name;
    EXPECT_EQ(pb_json.value_or(""), read_text(src / "payback.json")) << run_name;

    // 3. Trace summary matches Go byte-for-byte using the same seed.
    const auto gen_cfg = load_generator_config(src / "inputs" / "gen.json");
    ASSERT_TRUE(gen_cfg.has_value()) << run_name;
    const auto trace_dir = tmp.path() / "trace";
    std::filesystem::create_directories(trace_dir);
    const auto gen_loaded = gen_cfg.value_or(LoadedGeneratorConfig{});
    ASSERT_TRUE(generate_trace(gen_loaded.config, gen_loaded.sha256, trace_dir).has_value())
        << run_name;
    const auto trace = load_trace(trace_dir / "trace.csv.gz", gen_loaded.config.n_objects);
    ASSERT_TRUE(trace.has_value()) << run_name << ": " << trace.error().message;
    const auto ds = build_dataset(trace.value_or(CountTrace{}), 4096);
    ASSERT_TRUE(ds.has_value()) << run_name;
    const auto exp_res = load_experiment(src / "inputs" / "exp.json");
    ASSERT_TRUE(exp_res.has_value()) << run_name;
    const auto exp_val = exp_res.value_or(Experiment{});
    const auto wins = compute_windows(exp_val, trace.value_or(CountTrace{}).meta);
    ASSERT_TRUE(wins.has_value()) << run_name;
    const auto ts = generate_trace_summary(ds.value_or(Dataset{}), wins.value_or(Windows{}));
    ASSERT_TRUE(ts.has_value()) << run_name;
    const auto ts_json = encode_artifact(ts.value_or(TraceSummaryData{}));
    ASSERT_TRUE(ts_json.has_value()) << run_name;
    EXPECT_EQ(ts_json.value_or(""), read_text(src / "trace_summary.json")) << run_name;

    // 4. Proposal (and proposed_policy.json when feasible) matches Go byte-for-byte.
    const auto pol_doc =
        parse_strict_json(read_text(src / "inputs" / "policy.json"), /*allow_null=*/false);
    ASSERT_TRUE(pol_doc.has_value()) << run_name;
    const auto base_pol = parse_policy(pol_doc.value_or(nlohmann::json::object()));
    ASSERT_TRUE(base_pol.has_value()) << run_name;
    for (const auto& cat : res_exp.value_or(Experiment{}).size_categories) {
      const auto cdir = src / "categories" / cat.name;
      const auto full = read_artifact<FullData>(cdir / "full.json", kSchemaFullV3);
      ASSERT_TRUE(full.has_value()) << run_name << "/" << cat.name;
      const auto prop = propose(&exp_val, full.value_or(FullData{}), base_pol.value_or(Policy{}));
      ASSERT_TRUE(prop.has_value()) << run_name << "/" << cat.name << ": " << prop.error().message;
      const auto prop_json = encode_artifact(prop.value_or(ProposalResult{}).data);
      ASSERT_TRUE(prop_json.has_value()) << run_name << "/" << cat.name;
      EXPECT_EQ(prop_json.value_or(""), read_text(cdir / "proposal.json"))
          << run_name << "/" << cat.name;
      if (prop.value_or(ProposalResult{}).data.status == "FEASIBLE") {
        const auto pol_out = report_detail::encode_policy_json(
            prop.value_or(ProposalResult{}).policy.value_or(Policy{}));
        ASSERT_TRUE(pol_out.has_value()) << run_name << "/" << cat.name;
        EXPECT_EQ(pol_out.value_or(""), read_text(cdir / "proposed_policy.json"))
            << run_name << "/" << cat.name;
      }
    }
  }
}

TEST(Report, GeneratesReportAndRejectsMissingCorruptOrWrongSchemaFiles) {
  TempDir base("rpt_01_base");
  create_run_dir_fixture(base.path(), false);
  const auto md = generate_markdown_report(base.path());
  ASSERT_TRUE(md.has_value()) << md.error().message;
  for (const std::string_view num : {"125.75", "62.875", "132.5", "1257.5", "628.75", "1325"}) {
    EXPECT_THAT(md.value_or(""), HasSubstr(num));
  }

  const std::vector<std::filesystem::path> req_files = {
      "manifest.json",
      "trace_summary.json",
      "payback.json",
      std::filesystem::path("categories") / "4KiB" / "opt.json",
      std::filesystem::path("categories") / "4KiB" / "sweep.json",
      std::filesystem::path("categories") / "4KiB" / "full.json",
      std::filesystem::path("categories") / "4KiB" / "proposal.json",
      std::filesystem::path("categories") / "4KiB" / "proposed_policy.json",
      std::filesystem::path("categories") / "1GiB" / "opt.json",
      std::filesystem::path("categories") / "1GiB" / "sweep.json",
      std::filesystem::path("categories") / "1GiB" / "full.json",
      std::filesystem::path("categories") / "1GiB" / "proposal.json",
      std::filesystem::path("categories") / "1GiB" / "proposed_policy.json",
  };
  for (const auto& rf : req_files) {
    {
      TempDir tmp("rpt_01_miss");
      create_run_dir_fixture(tmp.path(), false);
      std::filesystem::remove(tmp.path() / rf);
      EXPECT_FALSE(generate_markdown_report(tmp.path()).has_value()) << "missing " << rf;
    }
    {
      TempDir tmp("rpt_01_bad");
      create_run_dir_fixture(tmp.path(), false);
      write_text(tmp.path() / rf, "NOT_VALID_JSON{{{");
      EXPECT_FALSE(generate_markdown_report(tmp.path()).has_value()) << "corrupt " << rf;
    }
    if (rf.filename() != "proposed_policy.json") {
      TempDir tmp("rpt_01_schema");
      create_run_dir_fixture(tmp.path(), false);
      std::string text = read_text(tmp.path() / rf);
      const std::size_t pos = text.find("\"rgw-tiering-algo/");
      ASSERT_NE(pos, std::string::npos) << rf;
      text.replace(pos, 18, "\"wrong-schema/");
      write_text(tmp.path() / rf, text);
      EXPECT_FALSE(generate_markdown_report(tmp.path()).has_value()) << "schema " << rf;
    }
  }
}

TEST(Report, ShowsExampleBannerOnlyWhenCostExampleIsTrue) {
  const std::string_view banner = "# COST MODEL IS AN EXAMPLE — RESULTS ARE NOT A RECOMMENDATION";
  TempDir with_banner("rpt_02_true");
  create_run_dir_fixture(with_banner.path(), true);
  const auto md_true = generate_markdown_report(with_banner.path());
  ASSERT_TRUE(md_true.has_value());
  EXPECT_TRUE(md_true.value_or("").starts_with(banner));

  TempDir no_banner("rpt_02_false");
  create_run_dir_fixture(no_banner.path(), false);
  const auto md_false = generate_markdown_report(no_banner.path());
  ASSERT_TRUE(md_false.has_value());
  EXPECT_FALSE(md_false.value_or("").starts_with(banner));
}

TEST(Report, ReadsOnlyRunDirectoryAndIsDeterministic) {
  TempDir tmp("rpt_05");
  create_run_dir_fixture(tmp.path(), false);
  std::filesystem::remove_all(tmp.path() / "inputs");

  const auto md1 = generate_markdown_report(tmp.path());
  const auto md2 = generate_markdown_report(tmp.path());
  ASSERT_TRUE(md1.has_value()) << md1.error().message;
  ASSERT_TRUE(md2.has_value()) << md2.error().message;
  EXPECT_EQ(md1.value_or(""), md2.value_or(""));
  EXPECT_THAT(md1.value_or(""),
              HasSubstr("| Category | Size | From→To | Move (cu) | Move per GiB | "
                        "Saving per day | Payback days |"));
  EXPECT_THAT(md1.value_or(""), HasSubstr("STANDARD→COLD"));
  // Verify sorted map rendering for Input Artifacts and Class Breakdown.
  const std::string text = md1.value_or("");
  const std::size_t inp_pos = text.find("### Input Artifacts");
  ASSERT_NE(inp_pos, std::string::npos);
  EXPECT_LT(text.find("`base_policy`", inp_pos), text.find("`cost`", inp_pos));
  EXPECT_LT(text.find("`cost`", inp_pos), text.find("`experiment`", inp_pos));
  EXPECT_LT(text.find("`experiment`", inp_pos), text.find("`trace`", inp_pos));
  EXPECT_LT(text.find("`trace`", inp_pos), text.find("`trace_meta`", inp_pos));
  const std::size_t cls_pos = text.find("### Class Breakdown");
  ASSERT_NE(cls_pos, std::string::npos);
  EXPECT_LT(text.find("| decay |", cls_pos), text.find("| steady |", cls_pos));
}

TEST(Report, CrossChecksRunArtifactsAndFailsClosed) {
  const auto set_infeasible = [](const std::filesystem::path& cdir) {
    auto full = read_artifact<FullData>(cdir / "full.json", kSchemaFullV3);
    ASSERT_TRUE(full.has_value());
    FullData f = full.value_or(FullData{});
    for (auto& c : f.candidates) {
      c.feasible = false;
    }
    ASSERT_TRUE(write_artifact(cdir / "full.json", f).has_value());
    auto prop = read_artifact<ProposalData>(cdir / "proposal.json", kSchemaProposalV2);
    ASSERT_TRUE(prop.has_value());
    ProposalData p = prop.value_or(ProposalData{});
    p.status = "NO_FEASIBLE_CANDIDATE";
    p.chosen_id.reset();
    p.chosen.reset();
    p.chosen_gap.reset();
    p.train_ties_with_chosen.reset();
    ASSERT_TRUE(write_artifact(cdir / "proposal.json", p).has_value());
    std::filesystem::remove(cdir / "proposed_policy.json");
  };

  struct Case {
    std::string name;
    std::function<void(const std::filesystem::path&)> mutate;
  };

  const std::vector<Case> cases = {
      {"delete_chosen_from_full",
       [](const auto& dir) {
         const auto fp = dir / "categories" / "4KiB" / "full.json";
         auto full = read_artifact<FullData>(fp, kSchemaFullV3).value_or(FullData{});
         full.candidates = {full.candidates[1]};
         ASSERT_TRUE(write_artifact(fp, full).has_value());
       }},
      {"duplicate_chosen_in_full",
       [](const auto& dir) {
         const auto fp = dir / "categories" / "4KiB" / "full.json";
         auto full = read_artifact<FullData>(fp, kSchemaFullV3).value_or(FullData{});
         full.candidates.push_back(full.candidates[0]);
         ASSERT_TRUE(write_artifact(fp, full).has_value());
       }},
      {"modify_proposal_chosen_metric",
       [](const auto& dir) {
         const auto pp = dir / "categories" / "4KiB" / "proposal.json";
         auto prop = read_artifact<ProposalData>(pp, kSchemaProposalV2).value_or(ProposalData{});
         ASSERT_TRUE(prop.chosen.has_value());
         CandidateB ch = prop.chosen.value_or(CandidateB{});
         ch.train.total += 999.0;
         prop.chosen = ch;
         ASSERT_TRUE(write_artifact(pp, prop).has_value());
       }},
      {"truncate_theta_in_proposed_policy",
       [](const auto& dir) {
         const auto pp = dir / "categories" / "4KiB" / "proposed_policy.json";
         auto doc = nlohmann::ordered_json::parse(read_text(pp));
         doc["tiers"] = nlohmann::ordered_json::array({doc["tiers"][0]});
         write_text(pp, doc.dump());
       }},
      {"add_tier_in_proposed_policy",
       [](const auto& dir) {
         const auto pp = dir / "categories" / "4KiB" / "proposed_policy.json";
         auto doc = nlohmann::ordered_json::parse(read_text(pp));
         doc["tiers"].push_back({{"storage_class", "EXTRA_TIER"},
                                 {"also_matches", nlohmann::json::array()},
                                 {"min_score", 0.0}});
         write_text(pp, doc.dump());
       }},
      {"add_unknown_key_to_proposed_policy",
       [](const auto& dir) {
         const auto pp = dir / "categories" / "4KiB" / "proposed_policy.json";
         auto doc = nlohmann::ordered_json::parse(read_text(pp));
         doc["extra_unknown_key"] = "bad";
         write_text(pp, doc.dump());
       }},
      {"copy_sweep_from_other_category",
       [](const auto& dir) {
         write_text(dir / "categories" / "4KiB" / "sweep.json",
                    read_text(dir / "categories" / "1GiB" / "sweep.json"));
       }},
      {"copy_opt_with_different_windows",
       [](const auto& dir) {
         const auto op = dir / "categories" / "4KiB" / "opt.json";
         auto opt = read_artifact<OPTData>(op, kSchemaOptV3).value_or(OPTData{});
         opt.windows = OPTWindows{.train_start = 999, .split = 1999, .end = 2999};
         ASSERT_TRUE(write_artifact(op, opt).has_value());
       }},
      {"status_maybe",
       [](const auto& dir) {
         const auto pp = dir / "categories" / "4KiB" / "proposal.json";
         std::string text = read_text(pp);
         const std::size_t pos = text.find("\"FEASIBLE\"");
         ASSERT_NE(pos, std::string::npos);
         text.replace(pos, 10, "\"MAYBE\"");
         write_text(pp, text);
       }},
      {"no_feasible_but_full_has_feasible",
       [](const auto& dir) {
         const auto cdir = dir / "categories" / "4KiB";
         auto prop = read_artifact<ProposalData>(cdir / "proposal.json", kSchemaProposalV2)
                         .value_or(ProposalData{});
         prop.status = "NO_FEASIBLE_CANDIDATE";
         prop.chosen_id.reset();
         prop.chosen.reset();
         prop.chosen_gap.reset();
         ASSERT_TRUE(write_artifact(cdir / "proposal.json", prop).has_value());
         std::filesystem::remove(cdir / "proposed_policy.json");
       }},
      {"proposed_policy_is_directory",
       [](const auto& dir) {
         const auto pp = dir / "categories" / "4KiB" / "proposed_policy.json";
         std::filesystem::remove(pp);
         std::filesystem::create_directory(pp);
       }},
      {"extra_category_directory",
       [](const auto& dir) {
         std::filesystem::create_directories(dir / "categories" / "extra_category");
       }},
      {"pareto_id_not_in_full",
       [](const auto& dir) {
         const auto pp = dir / "categories" / "4KiB" / "proposal.json";
         auto prop = read_artifact<ProposalData>(pp, kSchemaProposalV2).value_or(ProposalData{});
         prop.pareto = {"nonexistent_candidate_id"};
         ASSERT_TRUE(write_artifact(pp, prop).has_value());
       }},
      {"sweep_top_k_not_in_full",
       [](const auto& dir) {
         const auto sp = dir / "categories" / "4KiB" / "sweep.json";
         auto sw = read_artifact<SweepData>(sp, kSchemaSweepV3).value_or(SweepData{});
         sw.top_k[0].alpha = 0.999;
         sw.top_k[0].id = format_candidate_id(0.999, sw.top_k[0].theta, 0);
         ASSERT_TRUE(write_artifact(sp, sw).has_value());
       }},
      {"top_violator_cold_ratio_wrong_length",
       [&](const auto& dir) {
         const auto cdir = dir / "categories" / "4KiB";
         set_infeasible(cdir);
         const auto full =
             read_artifact<FullData>(cdir / "full.json", kSchemaFullV3).value_or(FullData{});
         auto prop = read_artifact<ProposalData>(cdir / "proposal.json", kSchemaProposalV2)
                         .value_or(ProposalData{});
         prop.top_violators = {ViolatorItem{
             .id = full.candidates[0].id,
             .violation = 1.0,
             .train = make_wm(1.0, {0.1, 0.2}),
         }};
         ASSERT_TRUE(write_artifact(cdir / "proposal.json", prop).has_value());
       }},
      {"category_is_link_to_directory",
       [](const auto& dir) {
         const auto cat = dir / "categories" / "4KiB";
         std::filesystem::rename(cat, dir / "moved");
         std::filesystem::create_directory_symlink(dir / "moved", cat);
       }},
      {"categories_is_a_file",
       [](const auto& dir) {
         std::filesystem::remove_all(dir / "categories");
         std::ofstream(dir / "categories") << "x";
       }},
  };

  for (const auto& tc : cases) {
    TempDir tmp("rpt_07_" + tc.name);
    create_run_dir_fixture(tmp.path(), false);
    tc.mutate(tmp.path());
    EXPECT_FALSE(generate_markdown_report(tmp.path()).has_value()) << tc.name;
    EXPECT_FALSE(std::filesystem::exists(tmp.path() / "report.md")) << tc.name;
  }
}

TEST(Report, RejectsUnstatableProposedPolicyInNoFeasibleReport) {
  TempDir tmp("rpt_04_b");
  create_run_dir_fixture(tmp.path(), false);
  const auto cdir = tmp.path() / "categories" / "4KiB";
  auto full = read_artifact<FullData>(cdir / "full.json", kSchemaFullV3).value_or(FullData{});
  for (auto& c : full.candidates) {
    c.feasible = false;
  }
  ASSERT_TRUE(write_artifact(cdir / "full.json", full).has_value());
  auto prop = read_artifact<ProposalData>(cdir / "proposal.json", kSchemaProposalV2)
                  .value_or(ProposalData{});
  prop.status = "NO_FEASIBLE_CANDIDATE";
  prop.chosen_id.reset();
  prop.chosen.reset();
  prop.chosen_gap.reset();
  ASSERT_TRUE(write_artifact(cdir / "proposal.json", prop).has_value());

  const auto pol_path = cdir / "proposed_policy.json";
  std::filesystem::remove(pol_path);
  std::filesystem::create_symlink(pol_path, pol_path);
  EXPECT_FALSE(generate_markdown_report(tmp.path()).has_value());
}

TEST(Report, WrapsTransitionSumsLikeGo) {
  TempDir tmp("rpt_wrap");
  create_run_dir_fixture(tmp.path(), false);
  const auto full_path = tmp.path() / "categories" / "4KiB" / "full.json";
  auto full = read_artifact<FullData>(full_path, kSchemaFullV3).value_or(FullData{});
  // Not the chosen candidate, whose copy in proposal.json has to stay equal.
  auto& cand = full.candidates.back();
  cand.train.transitions = std::map<std::string, std::int64_t>{
      {"a", std::numeric_limits<std::int64_t>::max()}, {"b", 1}};
  ASSERT_TRUE(write_artifact(full_path, full).has_value());
  const auto md = generate_markdown_report(tmp.path());
  ASSERT_TRUE(md.has_value()) << md.error().message;
  EXPECT_THAT(md.value_or(""), HasSubstr("| -9223372036854775808 |"));
}

TEST(Report, RendersOutOfRangePercentagesNullSpearmanAndNoFeasibleFields) {
  TempDir tmp("rpt_08");
  create_run_dir_fixture(tmp.path(), false);
  const auto sw_path = tmp.path() / "categories" / "4KiB" / "sweep.json";
  auto sw = read_artifact<SweepData>(sw_path, kSchemaSweepV3).value_or(SweepData{});
  sw.alphas[0].out_of_range =
      OutOfRangeStats{.records = 100, .zero = 10, .below_min = 5, .above_max = 15};
  ASSERT_TRUE(write_artifact(sw_path, sw).has_value());

  const auto prop_path = tmp.path() / "categories" / "4KiB" / "proposal.json";
  auto prop = read_artifact<ProposalData>(prop_path, kSchemaProposalV2).value_or(ProposalData{});
  prop.stability = StabilityStats{.k = 5, .spearman = std::nullopt};
  prop.train_ties_with_chosen = 3;
  ASSERT_TRUE(write_artifact(prop_path, prop).has_value());

  const auto md = generate_markdown_report(tmp.path());
  ASSERT_TRUE(md.has_value()) << md.error().message;
  EXPECT_THAT(md.value_or(""), HasSubstr("10%"));
  EXPECT_THAT(md.value_or(""), HasSubstr("5%"));
  EXPECT_THAT(md.value_or(""), HasSubstr("15%"));
  EXPECT_THAT(md.value_or(""), HasSubstr("Spearman=-"));
  EXPECT_THAT(md.value_or(""), HasSubstr("k=5"));
  EXPECT_THAT(md.value_or(""), HasSubstr("Train Ties With Chosen**: 3"));

  const auto cdir_1g = tmp.path() / "categories" / "1GiB";
  auto full_1g = read_artifact<FullData>(cdir_1g / "full.json", kSchemaFullV3).value_or(FullData{});
  for (auto& c : full_1g.candidates) {
    c.feasible = false;
  }
  ASSERT_TRUE(write_artifact(cdir_1g / "full.json", full_1g).has_value());
  auto prop_1g = read_artifact<ProposalData>(cdir_1g / "proposal.json", kSchemaProposalV2)
                     .value_or(ProposalData{});
  prop_1g.status = "NO_FEASIBLE_CANDIDATE";
  prop_1g.chosen_id.reset();
  prop_1g.chosen.reset();
  prop_1g.chosen_gap.reset();
  prop_1g.train_ties_with_chosen.reset();
  prop_1g.stability = StabilityStats{.k = 2, .spearman = std::nullopt};
  ASSERT_TRUE(write_artifact(cdir_1g / "proposal.json", prop_1g).has_value());
  std::filesystem::remove(cdir_1g / "proposed_policy.json");

  const auto md2 = generate_markdown_report(tmp.path());
  ASSERT_TRUE(md2.has_value()) << md2.error().message;
  const std::string text = md2.value_or("");
  const std::size_t idx = text.find("## Category 1GiB");
  ASSERT_NE(idx, std::string::npos);
  const std::string sec_1g = text.substr(idx);
  EXPECT_THAT(sec_1g, HasSubstr("- **Stability**: k=2, Spearman=-"));
  EXPECT_THAT(sec_1g, HasSubstr("- **Train Ties With Chosen**: -"));
  EXPECT_THAT(sec_1g, HasSubstr("- **Chosen Gap**: -"));
}

TEST(Report, RendersAlphaSummaryLayerBVsLayerAParetoAndRejectsMissingThetaStar) {
  TempDir tmp("rpt_09");
  create_run_dir_fixture(tmp.path(), false);
  const auto cdir_4k = tmp.path() / "categories" / "4KiB";
  auto sw = read_artifact<SweepData>(cdir_4k / "sweep.json", kSchemaSweepV3).value_or(SweepData{});
  CandidateA a1 = sw.alphas[0].kept[0];
  a1.train.ratio_to_opt = 0.91;
  a1.test.ratio_to_opt = 0.92;
  sw.alphas[0].kept[0] = a1;
  sw.alphas[0].best_unconstrained = a1;
  sw.alphas[0].counts =
      SweepCounts{.records_train = 11, .records_test = 12, .pairs_train = 13, .pairs_test = 14};

  CandidateA a2 = a1;
  a2.alpha = 0.8;
  a2.id = format_candidate_id(0.8, a2.theta, 0);
  a2.feasible = false;
  a2.train.total = 145.0;
  a2.train.ratio_to_opt = 1.15;
  AlphaArtifact alpha2;
  alpha2.alpha = 0.8;
  alpha2.source = "coarse";
  alpha2.n_candidates = 4;
  alpha2.theta_star_id = a2.id;
  alpha2.best_unconstrained = a2;
  alpha2.kept = {a2};
  alpha2.counts =
      SweepCounts{.records_train = 21, .records_test = 22, .pairs_train = 23, .pairs_test = 24};
  sw.alphas.push_back(alpha2);
  ASSERT_TRUE(write_artifact(cdir_4k / "sweep.json", sw).has_value());

  auto full = read_artifact<FullData>(cdir_4k / "full.json", kSchemaFullV3).value_or(FullData{});
  full.candidates[0].train.transitions.reset();
  full.candidates[0].test.transitions.reset();
  full.candidates[0].train.eval_jobs = 5;
  full.candidates[0].test.eval_jobs = 6;
  full.candidates[0].delta_total_train = 2.5;
  full.candidates[0].delta_total_test = 1.25;
  full.candidates[0].layer_a.train.ratio_to_opt = 0.888;
  full.candidates[0].layer_a.test.ratio_to_opt = 0.889;
  full.candidates[1].train.transitions = std::map<std::string, std::int64_t>{{"COLD", 7}};
  full.candidates[1].test.transitions = std::map<std::string, std::int64_t>{{"COLD", 8}};
  ASSERT_TRUE(write_artifact(cdir_4k / "full.json", full).has_value());

  auto prop = read_artifact<ProposalData>(cdir_4k / "proposal.json", kSchemaProposalV2)
                  .value_or(ProposalData{});
  prop.chosen = full.candidates[0];
  prop.pareto = {full.candidates[0].id, full.candidates[1].id};
  ASSERT_TRUE(write_artifact(cdir_4k / "proposal.json", prop).has_value());

  const auto md = generate_markdown_report(tmp.path());
  ASSERT_TRUE(md.has_value()) << md.error().message;
  const std::string text = md.value_or("");
  EXPECT_THAT(text, HasSubstr("- **VCS Modified**: `true`"));
  EXPECT_THAT(text, HasSubstr("| 0.5 | coarse | 0 | 4 | 11 | 12 | 13 | 14 | 130 | 0.91 | 130 | `" +
                              a1.id + "` | 65 | 0.92 |"));
  EXPECT_THAT(text, HasSubstr("| 0.8 | coarse | 0 | 4 | 21 | 22 | 23 | 24 | - | - | 145 | `" +
                              a2.id + "` | 65 | 0.92 |"));
  EXPECT_THAT(text, HasSubstr("| `" + full.candidates[0].id +
                              "` | 0 | - | - | 5 | 6 | 2.5 | 1.25 | 0.888 | 0.889 |"));
  EXPECT_THAT(text, HasSubstr("- **Pareto**: `" + full.candidates[0].id + "`, `" +
                              full.candidates[1].id + "`"));

  sw.alphas[0].theta_star_id = "not_in_kept_id";
  ASSERT_TRUE(write_artifact(cdir_4k / "sweep.json", sw).has_value());
  const auto bad = generate_markdown_report(tmp.path());
  ASSERT_FALSE(bad.has_value());
  EXPECT_THAT(bad.error().message, HasSubstr("theta_star_id \"not_in_kept_id\" not in kept"));
}

TEST(Report, RendersRecencySectionAndValidatesRecencyConsistency) {
  TempDir tmp("rpt_10");
  create_run_dir_fixture(tmp.path(), false);
  const auto md_no_rec = generate_markdown_report(tmp.path());
  ASSERT_TRUE(md_no_rec.has_value());
  EXPECT_THAT(md_no_rec.value_or(""), ::testing::Not(HasSubstr("## 4a.")));

  const auto opt_4k =
      read_artifact<OPTData>(tmp.path() / "categories" / "4KiB" / "opt.json", kSchemaOptV3)
          .value_or(OPTData{});
  RecencyData rec_4k;
  rec_4k.schema = std::string(kSchemaRecencyV1);
  rec_4k.category = Category{.name = "4KiB", .size_bytes = 4096};
  rec_4k.tiers = {"STANDARD", "COLD"};
  rec_4k.initial_tier = "STANDARD";
  rec_4k.windows = opt_4k.windows;
  rec_4k.idle_days = {30};
  rec_4k.min_object_size_bytes = 131072;
  rec_4k.feasible = true;
  rec_4k.feasible_test = true;
  rec_4k.train = make_wm(100.0, {0.05});
  rec_4k.train.ratio_to_opt = 100.0 / 125.75;
  rec_4k.train.transitions = std::map<std::string, std::int64_t>{{"STANDARD->COLD", 3}};
  rec_4k.test = make_wm(50.0, {0.02});
  rec_4k.test.ratio_to_opt = 50.0 / 62.875;
  rec_4k.test.transitions = std::map<std::string, std::int64_t>{{"STANDARD->COLD", 1}};
  rec_4k.transitions = {{"STANDARD->COLD", 4}};
  rec_4k.final_tier_fraction = {0.8, 0.2};
  ASSERT_TRUE(validate_artifact(rec_4k).has_value());

  RecencyData rec_1g = rec_4k;
  rec_1g.category = Category{.name = "1GiB", .size_bytes = 1073741824};
  rec_1g.train.total = 1000.0;
  rec_1g.train.ratio_to_opt = 1000.0 / 1257.5;
  rec_1g.test.total = 500.0;
  rec_1g.test.ratio_to_opt = 500.0 / 628.75;

  // Partial recency -> error.
  ASSERT_TRUE(
      write_artifact(tmp.path() / "categories" / "4KiB" / "recency.json", rec_4k).has_value());
  EXPECT_FALSE(generate_markdown_report(tmp.path()).has_value());

  // Complete recency -> section 4a rendered.
  ASSERT_TRUE(
      write_artifact(tmp.path() / "categories" / "1GiB" / "recency.json", rec_1g).has_value());
  const auto md_rec = generate_markdown_report(tmp.path());
  ASSERT_TRUE(md_rec.has_value()) << md_rec.error().message;
  const std::string text = md_rec.value_or("");
  const std::string_view heading = "## 4a. EWMA vs Recency Baseline (AWS Intelligent-Tiering)";
  const std::size_t sec_start = text.find(heading);
  ASSERT_NE(sec_start, std::string::npos);
  const std::size_t next_sec = text.find("\n## Category ", sec_start);
  ASSERT_NE(next_sec, std::string::npos);
  const std::string sec = text.substr(sec_start, next_sec - sec_start);

  EXPECT_THAT(sec,
              HasSubstr("Recency baseline: `idle_days` = [30], `min_object_size_bytes` = 131072."));
  EXPECT_THAT(sec, HasSubstr("Recency moves an object to tier j once it has not been accessed for "
                             "`idle_days[j-1]` consecutive days and returns it to the first tier "
                             "the day after any access; objects smaller than "
                             "`min_object_size_bytes` never move."));
  EXPECT_LT(sec.find("#### Test window"), sec.find("#### Train window"));
  EXPECT_THAT(
      sec,
      HasSubstr("| 4KiB | 62.875 | 66.25 | 50 | " + report_detail::fmt_float_g6(50.0 / 66.25) +
                " | " + report_detail::fmt_float_g6(66.25 / 62.875) + " | " +
                report_detail::fmt_float_g6(50.0 / 62.875) + " | - | 1 | false | true | [0.02] |"));
  EXPECT_THAT(sec, HasSubstr("| 1GiB | 628.75 | 662.5 | 500 | " +
                             report_detail::fmt_float_g6(500.0 / 662.5) + " | " +
                             report_detail::fmt_float_g6(662.5 / 628.75) + " | " +
                             report_detail::fmt_float_g6(500.0 / 628.75) +
                             " | - | 1 | false | true | [0.02] |"));
  EXPECT_THAT(
      sec,
      HasSubstr("| 4KiB | 125.75 | 132.5 | 100 | " + report_detail::fmt_float_g6(100.0 / 132.5) +
                " | " + report_detail::fmt_float_g6(132.5 / 125.75) + " | " +
                report_detail::fmt_float_g6(100.0 / 125.75) + " | - | 3 | true | true | [0.05] |"));
  EXPECT_THAT(sec, HasSubstr("| 1GiB | 1257.5 | 1325 | 1000 | " +
                             report_detail::fmt_float_g6(1000.0 / 1325.0) + " | " +
                             report_detail::fmt_float_g6(1325.0 / 1257.5) + " | " +
                             report_detail::fmt_float_g6(1000.0 / 1257.5) +
                             " | - | 3 | true | true | [0.05] |"));

  // Mismatched idle_days -> error.
  rec_1g.idle_days = {60};
  ASSERT_TRUE(
      write_artifact(tmp.path() / "categories" / "1GiB" / "recency.json", rec_1g).has_value());
  EXPECT_FALSE(generate_markdown_report(tmp.path()).has_value());
}

}  // namespace
}  // namespace tiering::algo
