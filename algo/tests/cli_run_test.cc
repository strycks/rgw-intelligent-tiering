// SPDX-License-Identifier: LGPL-2.1-or-later
#include <gtest/gtest.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdint>
#include <filesystem>
#include <map>
#include <nlohmann/json.hpp>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "cli_test_helpers.h"
#include "json_compare.h"
#include "temp_dir.h"
#include "tiering/algo/aggregate.h"
#include "tiering/algo/artifact.h"
#include "tiering/algo/config.h"
#include "tiering/algo/trace.h"

namespace tiering::algo {
namespace {

using cli_test::quote_json;
using cli_test::read_bytes;
using cli_test::run_sim;
using cli_test::write_bytes;
using cli_test::write_minimal_gen_exp;

TEST(CliRun, KeepsCategoriesIndependentAndOrderInvariant) {
  TempDir dir("cat01");
  const auto cost = dir.path() / "cost.json";
  const auto pol = dir.path() / "policy.json";
  const auto exp_a = write_minimal_gen_exp(
      dir.path(), cost, pol,
      R"([{"name":"4KiB","size_bytes":4096},{"name":"1MiB","size_bytes":1048576},{"name":"1GiB","size_bytes":1073741824}])",
      "[0.3,0.6]");
  const auto out_a = dir.path() / "runA";
  const auto res_a =
      run_sim({"run", "--experiment", exp_a, "--out-dir", out_a.string(), "--run-id", "RUN_CAT"});
  ASSERT_EQ(res_a.exit_code, 0) << res_a.stderr_text;

  const std::vector<std::pair<std::string, std::int64_t>> cats = {
      {"4KiB", 4096}, {"1MiB", 1048576}, {"1GiB", 1073741824}};
  std::set<std::string> found;
  for (const auto& entry : std::filesystem::directory_iterator(out_a / "categories")) {
    found.insert(entry.path().filename().string());
  }
  EXPECT_EQ(found, (std::set<std::string>{"4KiB", "1MiB", "1GiB"}));

  auto loaded_exp = load_experiment(exp_a).value();
  loaded_exp.resolved_trace = (out_a / "trace" / "trace.csv.gz").string();
  auto tr = load_trace(loaded_exp.resolved_trace, loaded_exp.max_objects).value();
  for (const auto& [name, size] : cats) {
    const auto cdir = out_a / "categories" / name;
    auto opt = read_artifact<OPTData>(cdir / "opt.json", kSchemaOptV3).value();
    auto sweep = read_artifact<SweepData>(cdir / "sweep.json", kSchemaSweepV3).value();
    auto full = read_artifact<FullData>(cdir / "full.json", kSchemaFullV3).value();
    auto prop = read_artifact<ProposalData>(cdir / "proposal.json", kSchemaProposalV2).value();
    EXPECT_EQ(opt.category.name, name);
    EXPECT_EQ(opt.category.size_bytes, size);
    EXPECT_EQ(sweep.category.name, name);
    EXPECT_EQ(sweep.category.size_bytes, size);
    EXPECT_EQ(full.category.name, name);
    EXPECT_EQ(full.category.size_bytes, size);
    EXPECT_EQ(prop.category.name, name);
    EXPECT_EQ(prop.category.size_bytes, size);
    auto ds = build_dataset(tr, size).value();
    for (const auto& obj : ds.objects) {
      EXPECT_EQ(obj.size, size);
    }
  }

  auto pb = read_artifact<PaybackData>(out_a / "payback.json", kSchemaPaybackV2).value();
  EXPECT_EQ(pb.rows.size(), 9U);

  TempDir dir_b("cat01_b");
  const auto exp_b = write_minimal_gen_exp(
      dir_b.path(), dir_b.path() / "cost.json", dir_b.path() / "policy.json",
      R"([{"name":"1GiB","size_bytes":1073741824},{"name":"4KiB","size_bytes":4096},{"name":"1MiB","size_bytes":1048576}])",
      "[0.3,0.6]");
  const auto out_b = dir_b.path() / "runB";
  const auto res_b =
      run_sim({"run", "--experiment", exp_b, "--out-dir", out_b.string(), "--run-id", "RUN_CAT"});
  ASSERT_EQ(res_b.exit_code, 0) << res_b.stderr_text;

  for (const auto& [name, size] : cats) {
    (void)size;
    for (const std::string file : {"opt.json", "sweep.json", "full.json", "proposal.json"}) {
      EXPECT_EQ(read_bytes(out_a / "categories" / name / file),
                read_bytes(out_b / "categories" / name / file))
          << name << "/" << file;
    }
  }
}

TEST(CliRun, RecordsAbsoluteManifestInputsAndFailsClosedOnUnreadableCost) {
  TempDir dir("man01");
  const std::filesystem::path examples(TIERING_ALGO_EXAMPLE_DIR);
  const auto cost = dir.path() / "cost.json";
  std::filesystem::copy_file(examples / "cost.aws-us-east-1.json", cost);
  std::filesystem::copy_file(examples / "base_policy.json", dir.path() / "policy.json");

  const std::string csv =
      "object_id,class,y_0,y_1\nobj_0000001,decay,2,1\nobj_0000002,steady,1,0\n";
  const auto sha = bytes_sha256(csv).value();
  write_bytes(dir.path() / "trace.csv", csv);
  write_bytes(
      dir.path() / "trace.meta.json",
      R"({"schema":"rgw-tiering-algo/trace/v2","source":"test","n_days":2,"n_objects":2,"trace_sha256":")" +
          sha + R"("})");
  write_bytes(
      dir.path() / "experiment.json",
      R"({"schema":"rgw-tiering-algo/experiment/v3","trace":"trace.csv","cost":"cost.json","base_policy":"policy.json",)"
      R"("size_categories":[{"name":"4KiB","size_bytes":4096}],"warmup_days":0,"train_fraction":0.5,)"
      R"("objective":{"minimize":"total_cost","constraints":[]},"alpha_grid":[0.5],)"
      R"("refine_rounds":0,"refine_top":1,"refine_points":2,)"
      R"("theta_grid":{"min":0.01,"max":10.0,"rel_step":0.1,"max_points":200},)"
      R"("k_per_alpha":1,"top_k":1,"cd":{"restarts":1,"max_rounds":1,"seed":1},)"
      R"("workers":1,"max_objects":10,"max_records":1000})");

  const auto out1 = dir.path() / "out1";
  const auto res1 = run_sim({"run", "--experiment", "experiment.json", "--out-dir", out1.string(),
                             "--run-id", "RUN_MAN_01"},
                            dir.path());
  ASSERT_EQ(res1.exit_code, 0) << res1.stderr_text;

  auto man = read_artifact<ManifestData>(out1 / "manifest.json", kSchemaManifestV4).value();
  const std::map<std::string, std::filesystem::path> expected_inputs = {
      {"experiment", dir.path() / "experiment.json"}, {"cost", cost},
      {"base_policy", dir.path() / "policy.json"},    {"trace", dir.path() / "trace.csv"},
      {"trace_meta", dir.path() / "trace.meta.json"},
  };
  EXPECT_EQ(man.inputs.size(), expected_inputs.size());
  for (const auto& [k, expected_path] : expected_inputs) {
    ASSERT_TRUE(man.inputs.contains(k)) << k;
    const auto& item = man.inputs.at(k);
    EXPECT_EQ(std::filesystem::path(item.path), expected_path) << k;
    EXPECT_TRUE(std::filesystem::path(item.path).is_absolute()) << k << ": " << item.path;
    EXPECT_EQ(item.sha256, file_sha256(expected_path).value()) << k;
  }
  EXPECT_NE(man.inputs.at("trace").path, man.inputs.at("trace_meta").path);
  EXPECT_NE(man.inputs.at("trace").sha256, man.inputs.at("trace_meta").sha256);

  if (::geteuid() != 0) {
    ASSERT_EQ(::chmod(cost.c_str(), 0000), 0);
    const auto out2 = dir.path() / "out2";
    const auto res2 = run_sim({"run", "--experiment", "experiment.json", "--out-dir", out2.string(),
                               "--run-id", "RUN_MAN_02"},
                              dir.path());
    ::chmod(cost.c_str(), 0644);
    EXPECT_EQ(res2.exit_code, 1);
    EXPECT_FALSE(std::filesystem::exists(out2 / "manifest.json"));
  }
}

TEST(CliRun, ReportsFullWindowAndRealPairCountsInLogs) {
  TempDir dir("log01");
  const auto exp_path =
      write_minimal_gen_exp(dir.path(), dir.path() / "cost.json", dir.path() / "policy.json",
                            R"([{"name":"4KiB","size_bytes":4096}])", "[0.3,0.5]");
  const auto out = dir.path() / "out";
  const auto res =
      run_sim({"run", "--experiment", exp_path, "--out-dir", out.string(), "--run-id", "RUN_LOG"});
  ASSERT_EQ(res.exit_code, 0) << res.stderr_text;

  auto opt = read_artifact<OPTData>(out / "categories" / "4KiB" / "opt.json", kSchemaOptV3).value();
  const auto opt_log = read_bytes(out / "logs" / "4KiB" / "opt.log");
  const std::string want_win = "windows: train=[2," + std::to_string(opt.windows.split) +
                               ") test=[" + std::to_string(opt.windows.split) + "," +
                               std::to_string(opt.windows.end) + ") full=[2," +
                               std::to_string(opt.windows.end) + ")";
  EXPECT_NE(opt_log.find(want_win), std::string::npos) << opt_log;

  auto sw =
      read_artifact<SweepData>(out / "categories" / "4KiB" / "sweep.json", kSchemaSweepV3).value();
  const auto sw_log = read_bytes(out / "logs" / "4KiB" / "sweep.log");
  bool has_positive_pairs = false;
  for (const auto& a : sw.alphas) {
    if (a.counts.pairs_train > 0) {
      has_positive_pairs = true;
    }
    const std::string needle = "records_train=" + std::to_string(a.counts.records_train) +
                               " records_test=" + std::to_string(a.counts.records_test) +
                               " pairs_train=" + std::to_string(a.counts.pairs_train) +
                               " pairs_test=" + std::to_string(a.counts.pairs_test);
    EXPECT_NE(sw_log.find(needle), std::string::npos) << needle << "\n" << sw_log;
  }
  EXPECT_TRUE(has_positive_pairs);
}

TEST(CliRun, MatchesRecencySubcommandAndRejectsBadIdleDaysBeforeCreatingOutDir) {
  TempDir dir("cli03");
  const auto exp_path =
      write_minimal_gen_exp(dir.path(), dir.path() / "cost.json", dir.path() / "policy.json",
                            R"([{"name":"4KiB","size_bytes":4096}])");
  const auto out = dir.path() / "run_rec";
  ASSERT_EQ(run_sim({"run", "--experiment", exp_path, "--out-dir", out.string(), "--run-id",
                     "RUN_REC_01"})
                .exit_code,
            0);
  const auto rec_out = dir.path() / "cmd_recency.json";
  const auto rec_res =
      run_sim({"recency", "--experiment", exp_path, "--category", "4KiB", "--opt",
               (out / "categories" / "4KiB" / "opt.json").string(), "--trace",
               (out / "trace" / "trace.csv.gz").string(), "--out", rec_out.string()});
  ASSERT_EQ(rec_res.exit_code, 0) << rec_res.stderr_text;
  EXPECT_EQ(read_bytes(out / "categories" / "4KiB" / "recency.json"), read_bytes(rec_out));

  const auto bad_out = dir.path() / "bad_rec_run";
  const auto bad_res = run_sim({"run", "--experiment", exp_path, "--out-dir", bad_out.string(),
                                "--recency-idle-days", "30"});
  EXPECT_EQ(bad_res.exit_code, 1);
  EXPECT_FALSE(std::filesystem::exists(bad_out));
}

TEST(CliRun, TraceOverrideReplacesExperimentTraceForSingleSteps) {
  TempDir dir("trace_override");
  const std::filesystem::path examples(TIERING_ALGO_EXAMPLE_DIR);
  const auto cost = dir.path() / "cost.json";
  const auto pol = dir.path() / "policy.json";
  std::filesystem::copy_file(examples / "cost.aws-us-east-1.json", cost);
  std::filesystem::copy_file(examples / "base_policy.json", pol);

  const std::string csv_a =
      "object_id,class,y_0,y_1,y_2,y_3\nobj_0,decay,1,0,0,0\nobj_1,steady,1,0,0,0\n";
  const std::string csv_b =
      "object_id,class,y_0,y_1,y_2,y_3\nobj_0,decay,50,50,50,50\nobj_1,steady,50,50,50,50\n";
  const auto write_trace = [&](const std::string& sub, const std::string& csv) {
    const auto d = dir.path() / sub;
    write_bytes(d / "trace.csv", csv);
    write_bytes(
        d / "trace.meta.json",
        R"({"schema":"rgw-tiering-algo/trace/v2","source":"test","n_days":4,"n_objects":2,"trace_sha256":")" +
            bytes_sha256(csv).value() + R"("})");
    return d / "trace.csv";
  };
  const auto tr_a = write_trace("a", csv_a);
  const auto tr_b = write_trace("b", csv_b);
  const auto exp_path = dir.path() / "exp.json";
  write_bytes(exp_path,
              std::string(R"({"schema":"rgw-tiering-algo/experiment/v3","trace":)") +
                  quote_json(tr_a.string()) + R"(,"cost":)" + quote_json(cost.string()) +
                  R"(,"base_policy":)" + quote_json(pol.string()) +
                  R"(,"size_categories":[{"name":"4KiB","size_bytes":4096}],"warmup_days":0,)"
                  R"("train_fraction":0.5,"objective":{"minimize":"total_cost","constraints":[]},)"
                  R"("alpha_grid":[0.5],"refine_rounds":0,"refine_top":1,"refine_points":2,)"
                  R"("theta_grid":{"min":0.1,"max":2.0,"rel_step":1.0,"max_points":32},)"
                  R"("k_per_alpha":1,"top_k":1,"cd":{"restarts":1,"max_rounds":1,"seed":7},)"
                  R"("workers":1,"max_objects":10,"max_records":1000})");

  const auto opt_a = dir.path() / "opt_a.json";
  const auto opt_b = dir.path() / "opt_b.json";
  ASSERT_EQ(run_sim({"opt", "--experiment", exp_path.string(), "--category", "4KiB", "--out",
                     opt_a.string()})
                .exit_code,
            0);
  ASSERT_EQ(run_sim({"opt", "--experiment", exp_path.string(), "--category", "4KiB", "--trace",
                     tr_b.string(), "--out", opt_b.string()})
                .exit_code,
            0);
  EXPECT_NE(read_bytes(opt_a), read_bytes(opt_b));
  EXPECT_EQ(file_sha256(opt_b).value(),
            "4ea94995fee983aed70f95b7d0a5202a08c9e0cc11863b087811e4535a83a9d2");

  const auto sw_b = dir.path() / "sw_b.json";
  const auto fu_b = dir.path() / "fu_b.json";
  const auto rec_b = dir.path() / "rec_b.json";
  ASSERT_EQ(run_sim({"sweep", "--experiment", exp_path.string(), "--category", "4KiB", "--opt",
                     opt_b.string(), "--trace", tr_b.string(), "--out", sw_b.string()})
                .exit_code,
            0);
  EXPECT_EQ(file_sha256(sw_b).value(),
            "872ee23e9c7e7a5f79c7e2e0b8a453a5ce3688b79d3a59403e6c08bd04a13570");
  ASSERT_EQ(run_sim({"simulate", "--experiment", exp_path.string(), "--category", "4KiB", "--sweep",
                     sw_b.string(), "--opt", opt_b.string(), "--trace", tr_b.string(), "--out",
                     fu_b.string()})
                .exit_code,
            0);
  EXPECT_EQ(file_sha256(fu_b).value(),
            "fbbbf90037896169be09d072e5a34ce8c9a504926f8ef88c634f07764d9246ec");
  ASSERT_EQ(run_sim({"recency", "--experiment", exp_path.string(), "--category", "4KiB", "--opt",
                     opt_b.string(), "--trace", tr_b.string(), "--out", rec_b.string()})
                .exit_code,
            0);
  EXPECT_EQ(file_sha256(rec_b).value(),
            "36a5187876dd766d37a6973fd89a4d32056ce94292259ae5ddfd83cb3aca6e9f");
}

TEST(CliRun, GeneratedTraceDigestMatchesGenLogAndManifest) {
  TempDir dir("gen_digest");
  const auto exp_path = std::filesystem::path(TIERING_ALGO_FIXTURE_DIR) / "experiment.tiny.json";
  const auto out = dir.path() / "run";
  ASSERT_EQ(run_sim({"run", "--experiment", exp_path.string(), "--out-dir", out.string(),
                     "--run-id", "NATIVE_GEN"})
                .exit_code,
            0);

  const auto run_trace = out / "trace" / "trace.csv.gz";
  const auto gz_sha = file_sha256(run_trace).value();
  auto man = read_artifact<ManifestData>(out / "manifest.json", kSchemaManifestV4).value();
  EXPECT_EQ(man.inputs.at("trace").sha256, gz_sha);
  EXPECT_NE(read_bytes(out / "logs" / "gen.log").find(gz_sha), std::string::npos);

  const auto gen_dir = dir.path() / "standalone";
  ASSERT_EQ(
      run_sim(
          {"gen", "--config",
           (std::filesystem::path(TIERING_ALGO_EXAMPLE_DIR) / "synthetic" / "tiny.json").string(),
           "--out-dir", gen_dir.string()})
          .exit_code,
      0);
  EXPECT_EQ(file_sha256(gen_dir / "trace.csv.gz").value(), gz_sha);
}

TEST(CliRun, TinyExperimentMatchesGoAndSingleSteps) {
  TempDir dir("tiny_e2e");
  const auto orig_exp_path =
      std::filesystem::path(TIERING_ALGO_FIXTURE_DIR) / "experiment.tiny.json";
  auto exp_doc = nlohmann::json::parse(read_bytes(orig_exp_path));
  exp_doc.erase("generator_config");
  const auto go_trace =
      std::filesystem::path(TIERING_ALGO_FIXTURE_DIR) / "go_tiny_trace" / "trace.csv.gz";
  exp_doc["trace"] = go_trace.string();
  exp_doc["cost"] =
      (std::filesystem::path(TIERING_ALGO_EXAMPLE_DIR) / "cost.aws-us-east-1.json").string();
  exp_doc["base_policy"] =
      (std::filesystem::path(TIERING_ALGO_EXAMPLE_DIR) / "base_policy.json").string();
  const auto exp_path = dir.path() / "experiment.tiny_fixed_trace.json";
  write_bytes(exp_path, exp_doc.dump(2));

  const auto out = dir.path() / "run";
  const auto res = run_sim({"run", "--experiment", exp_path.string(), "--out-dir", out.string(),
                            "--run-id", "TINY_GOLDEN"});
  ASSERT_EQ(res.exit_code, 0) << res.stderr_text;
  EXPECT_EQ(res.stdout_text, "");
  EXPECT_EQ(res.stderr_text,
            "run: complete, run_id=TINY_GOLDEN out_dir=" + out.string() + " categories=2\n");

  const std::vector<std::pair<std::string, std::string>> go_sha256 = {
      {"categories/128KiB/full.json",
       "e4f25024955046a9f659a023b24404268c643560e6313a39055680dede4cc36d"},
      {"categories/128KiB/opt.json",
       "9fd218e3cfbdd44c47cd7b8d9d3a3a445c38f2447ea98ca3dda28ee218c48bc8"},
      {"categories/128KiB/proposal.json",
       "b74fce828475f549d4b15b1d53a372043cd87f8e175d81bd1d3ab471c327b3aa"},
      {"categories/128KiB/proposed_policy.json",
       "0b2b590a4bba5d93646ca597c5da2c7a3cb118bc168931fd8059e35030684b8d"},
      {"categories/128KiB/recency.json",
       "1e082a8453d6daabed6238b33c7544c87d58716f4430f0565b942a03cf56f995"},
      {"categories/4KiB/full.json",
       "f115dce8e43e0188c245c0427bae55798034f425245d11765bcc2df8a0131531"},
      {"categories/4KiB/opt.json",
       "aedf3e86b71b25250064b3bddde2d117efd8d0b44dca37bcc3e231d99666d4d7"},
      {"categories/4KiB/proposal.json",
       "c0b56bf683da79d91287feb34c40897cf41652693de36bcac5f9517f9ddc6f81"},
      {"categories/4KiB/proposed_policy.json",
       "0b2b590a4bba5d93646ca597c5da2c7a3cb118bc168931fd8059e35030684b8d"},
      {"categories/4KiB/recency.json",
       "4346892ca1dc45e2344c2188121d32f898b806274fce485a04cc7f2ad154e400"},
      {"logs/128KiB/opt.log", "cb0db16c521acc26b70f5cda4bc74703d631dd05ce775fd4e3e95a525f654b83"},
      {"logs/128KiB/propose.log",
       "35743a383c4cdd945c9bf29a5227f590d5c14df42726d4ea88d700e4b676e32c"},
      {"logs/128KiB/recency.log",
       "d967fa63f79f4320880e1d684a800cc3a6f79cec49651d04415eb775a6d191ab"},
      {"logs/128KiB/simulate.log",
       "3ed9ea87d42b2769459f0fd0047b5ed480517f33745c9731bf0948d396ab6383"},
      {"logs/128KiB/sweep.log", "dcec15be1b7ed66f5398e330f4c1f6c0e0bf1e4e6020074511ced130407fb823"},
      {"logs/4KiB/opt.log", "0c66518750936c7fcb83b8376d51dcb028fe63962365c1486ae79c641d604352"},
      {"logs/4KiB/propose.log", "75cf2004591bdd7b8c8a33d60f667c64730eb68f491dbd8bb7582a9c96633268"},
      {"logs/4KiB/recency.log", "fcc86fce4e37932be9916b2f5221d4028586220bb26e929056a5506244a4c5f1"},
      {"logs/4KiB/simulate.log",
       "1bc3ac090f034747d90f88c9abe89caf821b7e4bcc2dfd42e582ede495d95586"},
      {"logs/4KiB/sweep.log", "dcec15be1b7ed66f5398e330f4c1f6c0e0bf1e4e6020074511ced130407fb823"},
      {"payback.json", "24b122a5077bbb7c8ad0cc20dc2b812fdb96000c305fc1aeff00a4b6741826ce"},
      {"trace_summary.json", "bb2a55e59ee5d050d5acbfc4bd0863758ef4654f7802c094caeadfc541ad7522"},
  };
  for (const auto& [rel, expected] : go_sha256) {
    EXPECT_EQ(file_sha256(out / rel).value(), expected) << rel;
  }
  // Go's math.Pow differs from std::pow in the last digits of theta_grid (max observed < 1e-15).
  for (const std::string cat : {"128KiB", "4KiB"}) {
    SCOPED_TRACE(cat);
    const std::string golden = TIERING_ALGO_FIXTURE_DIR "/go_tiny_run/" + cat + "_sweep.json.gz";
    test_util::expect_json_gz_near(read_bytes(out / "categories" / cat / "sweep.json"), golden,
                                   1e-14);
  }

  const auto trace_gz =
      std::filesystem::path(TIERING_ALGO_FIXTURE_DIR) / "go_tiny_trace" / "trace.csv.gz";
  EXPECT_EQ(bytes_sha256(test_util::gunzip_bytes(trace_gz)).value(),
            "81bad566b79e58cf003a53108ab28f5ec0520a46f24d55e97b43639176191d51");
  const auto gz_sha = file_sha256(trace_gz).value();
  auto man = read_artifact<ManifestData>(out / "manifest.json", kSchemaManifestV4).value();
  EXPECT_EQ(man.run_id, "TINY_GOLDEN");
  EXPECT_EQ(man.inputs.at("trace").sha256, gz_sha);

  const auto report_text = read_bytes(out / "report.md");
  EXPECT_NE(report_text.find("- **Compiler**: `"), std::string::npos);
  EXPECT_NE(report_text.find(gz_sha), std::string::npos);
  EXPECT_NE(read_bytes(out / "logs" / "report.log")
                .find("size_bytes: " + std::to_string(report_text.size())),
            std::string::npos);

  // Single steps produce byte-identical outputs to `run` on the same trace file.
  const auto step_dir = dir.path() / "steps";
  const auto tr_override = trace_gz.string();
  const auto opt_p = step_dir / "opt.json";
  const auto sw_p = step_dir / "sweep.json";
  const auto fu_p = step_dir / "full.json";
  const auto pr_d = step_dir / "proposal";
  const auto rec_p = step_dir / "recency.json";
  const auto rep_p = step_dir / "report.md";
  ASSERT_EQ(run_sim({"opt", "--experiment", exp_path.string(), "--category", "4KiB", "--trace",
                     tr_override, "--out", opt_p.string()})
                .exit_code,
            0);
  ASSERT_EQ(run_sim({"sweep", "--experiment", exp_path.string(), "--category", "4KiB", "--opt",
                     opt_p.string(), "--trace", tr_override, "--out", sw_p.string()})
                .exit_code,
            0);
  ASSERT_EQ(run_sim({"simulate", "--experiment", exp_path.string(), "--category", "4KiB", "--sweep",
                     sw_p.string(), "--opt", opt_p.string(), "--trace", tr_override, "--out",
                     fu_p.string()})
                .exit_code,
            0);
  ASSERT_EQ(run_sim({"propose", "--experiment", exp_path.string(), "--category", "4KiB", "--full",
                     fu_p.string(), "--out-dir", pr_d.string()})
                .exit_code,
            0);
  ASSERT_EQ(run_sim({"recency", "--experiment", exp_path.string(), "--category", "4KiB", "--opt",
                     opt_p.string(), "--trace", tr_override, "--out", rec_p.string()})
                .exit_code,
            0);
  ASSERT_EQ(run_sim({"report", "--run-dir", out.string(), "--out", rep_p.string()}).exit_code, 0);

  EXPECT_EQ(read_bytes(opt_p), read_bytes(out / "categories" / "4KiB" / "opt.json"));
  EXPECT_EQ(read_bytes(sw_p), read_bytes(out / "categories" / "4KiB" / "sweep.json"));
  EXPECT_EQ(read_bytes(fu_p), read_bytes(out / "categories" / "4KiB" / "full.json"));
  EXPECT_EQ(read_bytes(pr_d / "proposal.json"),
            read_bytes(out / "categories" / "4KiB" / "proposal.json"));
  EXPECT_EQ(read_bytes(pr_d / "proposed_policy.json"),
            read_bytes(out / "categories" / "4KiB" / "proposed_policy.json"));
  EXPECT_EQ(read_bytes(rec_p), read_bytes(out / "categories" / "4KiB" / "recency.json"));
  EXPECT_EQ(read_bytes(rep_p), report_text);
}

TEST(CliRun, RejectsZeroByteTracePathBeforeWritingManifest) {
  TempDir dir("nul_trace");
  const std::filesystem::path examples(TIERING_ALGO_EXAMPLE_DIR);
  const auto cost = dir.path() / "cost.json";
  const auto pol = dir.path() / "policy.json";
  std::filesystem::copy_file(examples / "cost.aws-us-east-1.json", cost);
  std::filesystem::copy_file(examples / "base_policy.json", pol);

  const auto tr_dir = dir.path() / "trace";
  ASSERT_EQ(run_sim({"gen", "--config", (examples / "synthetic" / "tiny.json").string(),
                     "--out-dir", tr_dir.string()})
                .exit_code,
            0);
  const auto exp_path = dir.path() / "exp.json";
  write_bytes(exp_path,
              std::string(R"({"schema":"rgw-tiering-algo/experiment/v3","trace":)") +
                  quote_json((tr_dir / "trace.csv.gz").string())
                      .substr(0, quote_json((tr_dir / "trace.csv.gz").string()).size() - 1) +
                  R"(\u0000extra.gz","cost":)" + quote_json(cost.string()) + R"(,"base_policy":)" +
                  quote_json(pol.string()) +
                  R"(,"size_categories":[{"name":"4KiB","size_bytes":4096}],"warmup_days":0,)"
                  R"("train_fraction":0.5,"objective":{"minimize":"total_cost","constraints":[]},)"
                  R"("alpha_grid":[0.5],"refine_rounds":0,"refine_top":1,"refine_points":2,)"
                  R"("theta_grid":{"min":0.1,"max":2.0,"rel_step":1.0,"max_points":32},)"
                  R"("k_per_alpha":1,"top_k":1,"cd":{"restarts":1,"max_rounds":1,"seed":7},)"
                  R"("workers":1,"max_objects":50,"max_records":50000})");

  const auto out = dir.path() / "out";
  const auto res = run_sim({"run", "--experiment", exp_path.string(), "--out-dir", out.string()});
  EXPECT_EQ(res.exit_code, 1);
  EXPECT_TRUE(res.stderr_text.starts_with("error: run: generate manifest: input trace "))
      << res.stderr_text;
  EXPECT_FALSE(std::filesystem::exists(out / "manifest.json"));
}

TEST(CliRun, ChecksOutDirAsSuppliedWithoutNormalizing) {
  TempDir dir("outdir_raw");
  const auto exp_path =
      write_minimal_gen_exp(dir.path(), dir.path() / "cost.json", dir.path() / "policy.json",
                            R"([{"name":"4KiB","size_bytes":4096}])");
  write_bytes(dir.path() / "file", "regular");
  const auto sneaky = dir.path() / "file" / ".." / "out";
  const auto res_sneaky = run_sim({"run", "--experiment", exp_path, "--out-dir", sneaky.string()});
  EXPECT_EQ(res_sneaky.exit_code, 1);
  EXPECT_FALSE(std::filesystem::exists(dir.path() / "out"));

  write_bytes(dir.path() / "out" / "canary.txt", "keep");
  const auto res_rel = run_sim({"run", "--experiment", exp_path, "--out-dir", "./out"}, dir.path());
  EXPECT_EQ(res_rel.exit_code, 1);
  EXPECT_EQ(res_rel.stderr_text, "error: run: out-dir ./out is not empty\n");

  // Symlink followed by .. where the cleaned destination already contains a different trace.
  std::filesystem::create_directories(dir.path() / "real" / "sub");
  std::filesystem::create_symlink(dir.path() / "real" / "sub", dir.path() / "link");
  write_bytes(dir.path() / "mixed" / "trace" / "trace.csv.gz", "existing");
  write_bytes(dir.path() / "mixed" / "trace" / "trace.meta.json", "{}");
  const auto res_mixed =
      run_sim({"run", "--experiment", exp_path, "--out-dir", "link/../mixed"}, dir.path());
  EXPECT_EQ(res_mixed.exit_code, 1);
  EXPECT_FALSE(std::filesystem::exists(dir.path() / "real" / "mixed"));
  EXPECT_FALSE(std::filesystem::exists(dir.path() / "mixed" / "manifest.json"));

  // Clean relative ./out writes cleaned out/report.md in report.log.
  const auto res_clean =
      run_sim({"run", "--experiment", exp_path, "--out-dir", "./clean_out"}, dir.path());
  ASSERT_EQ(res_clean.exit_code, 0) << res_clean.stderr_text;
  EXPECT_NE(read_bytes(dir.path() / "clean_out" / "logs" / "report.log")
                .find("output: clean_out/report.md\n"),
            std::string::npos);

  // Clean symlink/.. writes manifest referencing the actual cleaned trace that was read.
  const auto res_fresh =
      run_sim({"run", "--experiment", exp_path, "--out-dir", "link/../fresh"}, dir.path());
  ASSERT_EQ(res_fresh.exit_code, 0) << res_fresh.stderr_text;
  const auto fresh_gz = dir.path() / "fresh" / "trace" / "trace.csv.gz";
  auto fresh_man =
      read_artifact<ManifestData>(dir.path() / "fresh" / "manifest.json", kSchemaManifestV4)
          .value();
  EXPECT_EQ(std::filesystem::path(fresh_man.inputs.at("trace").path), fresh_gz);
  EXPECT_EQ(fresh_man.inputs.at("trace").sha256, file_sha256(fresh_gz).value());
}

TEST(CliRun, WritesStepLogsWithUmaskAndArtifactsPrivate) {
  TempDir dir("umask_modes");
  const auto exp_path =
      write_minimal_gen_exp(dir.path(), dir.path() / "cost.json", dir.path() / "policy.json",
                            R"([{"name":"4KiB","size_bytes":4096}])");
  const auto run_with_umask = [&](const std::string& mask, const std::filesystem::path& out) {
    const auto res = cli_test::run_sim_with_umask(
        mask,
        {"run", "--experiment", exp_path, "--out-dir", out.string(), "--run-id", "MASK_TEST"});
    ASSERT_EQ(res.exit_code, 0) << res.stderr_text;
  };
  const auto mode_of = [](const std::filesystem::path& p) {
    struct stat st{};
    EXPECT_EQ(::stat(p.c_str(), &st), 0) << p;
    return st.st_mode & 0777;
  };

  const auto out02 = dir.path() / "out02";
  run_with_umask("0002", out02);
  EXPECT_EQ(mode_of(out02), 0755U);
  EXPECT_EQ(mode_of(out02 / "logs"), 0755U);
  EXPECT_EQ(mode_of(out02 / "categories" / "4KiB"), 0755U);

  const auto out22 = dir.path() / "out22";
  run_with_umask("0022", out22);
  EXPECT_EQ(mode_of(out22), 0755U);
  EXPECT_EQ(mode_of(out22 / "logs" / "gen.log"), 0644U);
  EXPECT_EQ(mode_of(out22 / "logs" / "4KiB" / "opt.log"), 0644U);
  EXPECT_EQ(mode_of(out22 / "logs" / "report.log"), 0644U);
  EXPECT_EQ(mode_of(out22 / "manifest.json"), 0600U);
  EXPECT_EQ(mode_of(out22 / "payback.json"), 0600U);
  EXPECT_EQ(mode_of(out22 / "categories" / "4KiB" / "opt.json"), 0600U);
  EXPECT_EQ(mode_of(out22 / "categories" / "4KiB" / "proposed_policy.json"), 0600U);
  EXPECT_EQ(mode_of(out22 / "report.md"), 0600U);

  const auto out77 = dir.path() / "out77";
  run_with_umask("0077", out77);
  EXPECT_EQ(mode_of(out77), 0700U);
  EXPECT_EQ(mode_of(out77 / "logs" / "gen.log"), 0600U);
  EXPECT_EQ(mode_of(out77 / "manifest.json"), 0600U);
}

}  // namespace
}  // namespace tiering::algo
