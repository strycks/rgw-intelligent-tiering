// SPDX-License-Identifier: LGPL-2.1-or-later
#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "cli_test_helpers.h"
#include "temp_dir.h"

namespace tiering::algo {
namespace {

using cli_test::init_pipeline;
using cli_test::PipelineSetup;
using cli_test::read_bytes;
using cli_test::run_sim;
using cli_test::take_snapshot;
using cli_test::write_bytes;
using cli_test::write_minimal_gen_exp;

constexpr std::string_view kMainUsage =
    "Usage: rgw-tiering-sim <subcommand> [flags]\n"
    "Subcommands:\n"
    "  gen      --config <synthetic.json> --out-dir <dir>\n"
    "  opt      --experiment <exp.json> --category <name> --out <opt.json> [--trace <trace>]\n"
    "  sweep    --experiment <exp.json> --category <name> --opt <opt.json> --out <sweep.json> "
    "[--trace <trace>]\n"
    "  simulate --experiment <exp.json> --category <name> --sweep <sweep.json> --opt <opt.json> "
    "--out <full.json> [--trace <trace>]\n"
    "  propose  --experiment <exp.json> --category <name> --full <full.json> --out-dir <dir>\n"
    "  recency  --experiment <exp.json> --category <name> --opt <opt.json> --out <recency.json> "
    "[--trace <trace>] [--idle-days 30,90] [--min-size-bytes 131072]\n"
    "  report   --run-dir <dir> --out <report.md>\n"
    "  run      --experiment <exp.json> --out-dir <dir> [--run-id <id>] [--recency-idle-days "
    "30,90] [--recency-min-size-bytes 131072]\n";

TEST(Cli, MatchesGoUsageAndHelpForEverySubcommand) {
  {
    const auto res = run_sim({});
    EXPECT_EQ(res.exit_code, 1);
    EXPECT_EQ(res.stdout_text, "");
    EXPECT_EQ(res.stderr_text, kMainUsage);
  }
  {
    const auto res = run_sim({"nope"});
    EXPECT_EQ(res.exit_code, 1);
    EXPECT_EQ(res.stdout_text, "");
    EXPECT_EQ(res.stderr_text,
              std::string("unknown subcommand \"nope\"\n") + std::string(kMainUsage));
  }

  struct HelpCase {
    std::string cmd;
    std::string stderr_text;
  };

  const std::vector<HelpCase> cases = {
      {"gen",
       "Usage of gen:\n"
       "  -config string\n    \tpath to synthetic trace config JSON\n"
       "  -out-dir string\n    \toutput directory for generated trace files\n"
       "error: gen: flag: help requested\n"},
      {"opt",
       "Usage of opt:\n"
       "  -category string\n    \tsize category name\n"
       "  -experiment string\n    \tpath to experiment.json\n"
       "  -out string\n    \toutput path for opt.json\n"
       "  -trace string\n    \toptional path to trace file override\n"
       "error: opt: flag: help requested\n"},
      {"sweep",
       "Usage of sweep:\n"
       "  -category string\n    \tsize category name\n"
       "  -experiment string\n    \tpath to experiment.json\n"
       "  -opt string\n    \tpath to opt.json\n"
       "  -out string\n    \toutput path for sweep.json\n"
       "  -trace string\n    \toptional path to trace file override\n"
       "error: sweep: flag: help requested\n"},
      {"simulate",
       "Usage of simulate:\n"
       "  -category string\n    \tsize category name\n"
       "  -experiment string\n    \tpath to experiment.json\n"
       "  -opt string\n    \tpath to opt.json\n"
       "  -out string\n    \toutput path for full.json\n"
       "  -sweep string\n    \tpath to sweep.json\n"
       "  -trace string\n    \toptional path to trace file override\n"
       "error: simulate: flag: help requested\n"},
      {"propose",
       "Usage of propose:\n"
       "  -category string\n    \tsize category name\n"
       "  -experiment string\n    \tpath to experiment.json\n"
       "  -full string\n    \tpath to full.json\n"
       "  -out-dir string\n    \toutput directory for proposal artifacts\n"
       "error: propose: flag: help requested\n"},
      {"recency",
       "Usage of recency:\n"
       "  -category string\n    \tsize category name\n"
       "  -experiment string\n    \tpath to experiment.json\n"
       "  -idle-days string\n    \tcomma-separated idle days (default \"30,90\")\n"
       "  -min-size-bytes int\n    \tmin object size in bytes (default 131072)\n"
       "  -opt string\n    \tpath to opt.json\n"
       "  -out string\n    \toutput path for recency.json\n"
       "  -trace string\n    \toptional path to trace file override\n"
       "error: recency: flag: help requested\n"},
      {"report",
       "Usage of report:\n"
       "  -out string\n    \toutput path for report.md\n"
       "  -run-dir string\n    \tpath to run output directory\n"
       "error: report: flag: help requested\n"},
      {"run",
       "Usage of run:\n"
       "  -experiment string\n    \tpath to experiment.json\n"
       "  -out-dir string\n    \toutput directory for run artifacts\n"
       "  -recency-idle-days string\n    \tcomma-separated idle days for recency baseline "
       "(default \"30,90\")\n"
       "  -recency-min-size-bytes int\n    \tmin object size in bytes for recency baseline "
       "(default 131072)\n"
       "  -run-id string\n    \toptional deterministic run ID\n"
       "error: run: flag: help requested\n"},
  };
  for (const auto& c : cases) {
    const auto res = run_sim({c.cmd, "-h"});
    EXPECT_EQ(res.exit_code, 1) << c.cmd;
    EXPECT_EQ(res.stdout_text, "") << c.cmd;
    EXPECT_EQ(res.stderr_text, c.stderr_text) << c.cmd;
  }
}

TEST(Cli, MatchesGoGenFlagTerminationAndErrors) {
  const std::string tiny =
      (std::filesystem::path(TIERING_ALGO_EXAMPLE_DIR) / "synthetic" / "tiny.json").string();
  for (const std::vector<std::string>& tail :
       std::vector<std::vector<std::string>>{{"--"}, {"--", "--bogus"}, {"extra", "--bogus"}}) {
    TempDir dir("gen_term");
    std::vector<std::string> args{"gen", "--config", tiny, "--out-dir", dir.path().string()};
    args.insert(args.end(), tail.begin(), tail.end());
    const auto res = run_sim(args);
    EXPECT_EQ(res.exit_code, 0) << res.stderr_text;
    EXPECT_EQ(res.stdout_text, "");
    EXPECT_TRUE(std::filesystem::exists(dir.path() / "trace.csv.gz"));
    EXPECT_TRUE(std::filesystem::exists(dir.path() / "trace.meta.json"));
  }
  const std::string expected_help =
      "Usage of gen:\n"
      "  -config string\n    \tpath to synthetic trace config JSON\n"
      "  -out-dir string\n    \toutput directory for generated trace files\n"
      "error: gen: flag: help requested\n";
  for (const std::string flag : {"-h", "--h", "--help", "-help", "-h=true"}) {
    const auto res = run_sim({"gen", flag});
    EXPECT_EQ(res.exit_code, 1);
    EXPECT_EQ(res.stderr_text, expected_help);
  }
  EXPECT_EQ(run_sim({"gen"}).stderr_text,
            "error: gen: both --config and --out-dir must be specified\n");
  EXPECT_NE(run_sim({"gen", "--bogus=x"}).stderr_text.find("flag provided but not defined: -bogus"),
            std::string::npos);
  EXPECT_NE(run_sim({"gen", "---bad"}).stderr_text.find("bad flag syntax: ---bad"),
            std::string::npos);
  EXPECT_NE(run_sim({"gen", "--config"}).stderr_text.find("flag needs an argument: -config"),
            std::string::npos);
}

TEST(Cli, MatchesGoFlagAndCategoryErrorLines) {
  PipelineSetup s;
  init_pipeline(s, /*include_1mib=*/true);
  const auto exp = s.exp_path.string();
  const auto opt4 = s.opt_path.string();
  const auto sw4 = s.sweep_path.string();
  const auto fu4 = s.full_path.string();
  const auto opt1 = (s.root.path() / "opt1.json").string();
  const auto sw1 = (s.root.path() / "sw1.json").string();
  ASSERT_EQ(run_sim({"opt", "--experiment", exp, "--category", "1MiB", "--out", opt1}).exit_code,
            0);
  ASSERT_EQ(
      run_sim({"sweep", "--experiment", exp, "--category", "1MiB", "--opt", opt1, "--out", sw1})
          .exit_code,
      0);

  struct ErrCase {
    std::string name;
    std::vector<std::string> args;
    std::string expected_stderr;
  };

  const std::string dummy = (s.root.path() / "never_created").string();
  const std::vector<ErrCase> cases = {
      {"missing_opt",
       {"opt", "--experiment", exp},
       "error: opt: all of --experiment, --category, and --out must be specified\n"},
      {"missing_sweep",
       {"sweep", "--experiment", exp},
       "error: sweep: all of --experiment, --category, --opt, and --out must be specified\n"},
      {"missing_simulate",
       {"simulate", "--experiment", exp},
       "error: simulate: all of --experiment, --category, --sweep, --opt, and --out must be "
       "specified\n"},
      {"missing_propose",
       {"propose", "--experiment", exp},
       "error: propose: all of --experiment, --category, --full, and --out-dir must be "
       "specified\n"},
      {"missing_recency",
       {"recency", "--experiment", exp},
       "error: recency: all of --experiment, --category, --opt, and --out must be specified\n"},
      {"missing_report",
       {"report", "--run-dir", s.run_dir.string()},
       "error: report: both --run-dir and --out must be specified\n"},
      {"missing_run",
       {"run", "--experiment", exp},
       "error: run: both --experiment and --out-dir must be specified\n"},
      {"unknown_cat_opt",
       {"opt", "--experiment", exp, "--category", "nope", "--out", dummy},
       "error: opt: category \"nope\" not found in experiment size_categories\n"},
      {"unknown_cat_sweep",
       {"sweep", "--experiment", exp, "--category", "nope", "--opt", opt4, "--out", dummy},
       "error: sweep: category \"nope\" not found in experiment size_categories\n"},
      {"unknown_cat_sim",
       {"simulate", "--experiment", exp, "--category", "nope", "--sweep", sw4, "--opt", opt4,
        "--out", dummy},
       "error: simulate: category \"nope\" not found in experiment size_categories\n"},
      {"unknown_cat_propose",
       {"propose", "--experiment", exp, "--category", "nope", "--full", fu4, "--out-dir", dummy},
       "error: propose: category \"nope\" not found in experiment size_categories\n"},
      {"unknown_cat_recency",
       {"recency", "--experiment", exp, "--category", "nope", "--opt", opt4, "--out", dummy},
       "error: recency: category \"nope\" not found in experiment size_categories\n"},
      {"mismatch_sweep_opt",
       {"sweep", "--experiment", exp, "--category", "1MiB", "--opt", opt4, "--out", dummy},
       "error: sweep: opt.json category mismatch: got 4KiB (4096), want 1MiB (1048576)\n"},
      {"mismatch_sim_sweep",
       {"simulate", "--experiment", exp, "--category", "1MiB", "--sweep", sw4, "--opt", opt4,
        "--out", dummy},
       "error: simulate: sweep.json category mismatch: got 4KiB (4096), want 1MiB (1048576)\n"},
      {"mismatch_sim_opt",
       {"simulate", "--experiment", exp, "--category", "1MiB", "--sweep", sw1, "--opt", opt4,
        "--out", dummy},
       "error: simulate: opt.json category mismatch: got 4KiB (4096), want 1MiB (1048576)\n"},
      {"mismatch_propose_full",
       {"propose", "--experiment", exp, "--category", "1MiB", "--full", fu4, "--out-dir", dummy},
       "error: propose: full.json category mismatch: got 4KiB (4096), want 1MiB (1048576)\n"},
      {"mismatch_recency_opt",
       {"recency", "--experiment", exp, "--category", "1MiB", "--opt", opt4, "--out", dummy},
       "error: recency: opt.json category mismatch: got 4KiB (4096), want 1MiB (1048576)\n"},
      {"run_idle_empty",
       {"run", "--experiment", exp, "--out-dir", dummy, "--recency-idle-days", ""},
       "error: run: invalid --recency-idle-days: cannot be empty\n"},
      {"run_idle_ws",
       {"run", "--experiment", exp, "--out-dir", dummy, "--recency-idle-days", "30, 90"},
       "error: run: invalid --recency-idle-days: contains whitespace: \" 90\"\n"},
      {"run_idle_syntax",
       {"run", "--experiment", exp, "--out-dir", dummy, "--recency-idle-days", "30,abc"},
       "error: run: invalid --recency-idle-days: invalid integer \"abc\": strconv.ParseInt: "
       "parsing \"abc\": invalid syntax\n"},
      {"run_idle_len",
       {"run", "--experiment", exp, "--out-dir", dummy, "--recency-idle-days", "30"},
       "error: run: invalid recency config: idle_days length 1 != nTiers-1 (2)\n"},
      {"run_neg_min_size",
       {"run", "--experiment", "/nonexistent", "--out-dir", dummy, "--recency-min-size-bytes",
        "-1"},
       "error: run: --recency-min-size-bytes cannot be negative (-1)\n"},
      {"run_bad_run_id",
       {"run", "--experiment", exp, "--out-dir", dummy, "--run-id", "bad id!"},
       "error: run: invalid run-id \"bad id!\": must match ^[0-9A-Za-z._-]{1,64}$\n"},
      {"recency_idle_ws",
       {"recency", "--experiment", exp, "--category", "4KiB", "--opt", opt4, "--out", dummy,
        "--idle-days", "30, 90"},
       "error: recency: invalid --idle-days: contains whitespace: \" 90\"\n"},
      {"recency_idle_empty",
       {"recency", "--experiment", exp, "--category", "4KiB", "--opt", opt4, "--out", dummy,
        "--idle-days", ""},
       "error: recency: invalid --idle-days: cannot be empty\n"},
      {"recency_neg_min_size",
       {"recency", "--experiment", exp, "--category", "4KiB", "--opt", opt4, "--out", dummy,
        "--min-size-bytes", "-1"},
       "error: recency: run recency replay: invalid config: min_object_size_bytes cannot be "
       "negative (-1)\n"},
  };

  for (const auto& c : cases) {
    const auto res = run_sim(c.args);
    EXPECT_EQ(res.exit_code, 1) << c.name;
    EXPECT_EQ(res.stdout_text, "") << c.name;
    EXPECT_EQ(res.stderr_text, c.expected_stderr) << c.name;
  }

  auto opt_json = nlohmann::json::parse(read_bytes(s.opt_path));
  opt_json["windows"]["split"] = opt_json["windows"]["split"].get<int>() + 1;
  const auto opt_bad_win = s.root.path() / "opt_bad_win.json";
  write_bytes(opt_bad_win, opt_json.dump());
  const auto win_res = run_sim({"recency", "--experiment", exp, "--category", "4KiB", "--opt",
                                opt_bad_win.string(), "--out", dummy});
  EXPECT_EQ(win_res.exit_code, 1);
  EXPECT_EQ(win_res.stderr_text,
            "error: recency: opt.json windows mismatch: got [2,12,20), want [2,11,20)\n");

  const auto bad_flag_res = run_sim({"opt", "--bogus=1"});
  EXPECT_EQ(bad_flag_res.exit_code, 1);
  EXPECT_EQ(bad_flag_res.stdout_text, "");
  EXPECT_EQ(bad_flag_res.stderr_text,
            "flag provided but not defined: -bogus\n"
            "Usage of opt:\n"
            "  -category string\n    \tsize category name\n"
            "  -experiment string\n    \tpath to experiment.json\n"
            "  -out string\n    \toutput path for opt.json\n"
            "  -trace string\n    \toptional path to trace file override\n"
            "error: opt: flag provided but not defined: -bogus\n");

  const auto bad_int_res =
      run_sim({"run", "--experiment", exp, "--out-dir", dummy, "--recency-min-size-bytes", "abc"});
  EXPECT_EQ(bad_int_res.exit_code, 1);
  EXPECT_EQ(bad_int_res.stderr_text,
            "invalid value \"abc\" for flag -recency-min-size-bytes: parse error\n"
            "Usage of run:\n"
            "  -experiment string\n    \tpath to experiment.json\n"
            "  -out-dir string\n    \toutput directory for run artifacts\n"
            "  -recency-idle-days string\n    \tcomma-separated idle days for recency baseline "
            "(default \"30,90\")\n"
            "  -recency-min-size-bytes int\n    \tmin object size in bytes for recency baseline "
            "(default 131072)\n"
            "  -run-id string\n    \toptional deterministic run ID\n"
            "error: run: invalid value \"abc\" for flag -recency-min-size-bytes: parse error\n");
  EXPECT_FALSE(std::filesystem::exists(dummy));
}

TEST(Cli, RejectsNonEmptyRunDirAndStaleProposedPolicy) {
  TempDir dir("prop02");
  const auto exp_path =
      write_minimal_gen_exp(dir.path(), dir.path() / "cost.json", dir.path() / "policy.json",
                            R"([{"name":"4KiB","size_bytes":4096}])");
  const auto non_empty = dir.path() / "nonempty";
  write_bytes(non_empty / "canary.txt", "pre-existing data");

  const auto run_res = run_sim({"run", "--experiment", exp_path, "--out-dir", non_empty.string()});
  EXPECT_EQ(run_res.exit_code, 1);
  EXPECT_EQ(run_res.stdout_text, "");
  EXPECT_EQ(run_res.stderr_text, "error: run: out-dir " + non_empty.string() + " is not empty\n");
  EXPECT_EQ(read_bytes(non_empty / "canary.txt"), "pre-existing data");

  const auto inf_dir = dir.path() / "infeasible";
  write_bytes(inf_dir / "proposed_policy.json", R"({"old":"policy"})");
  const std::string full_json =
      R"({"schema":"rgw-tiering-algo/full/v3","category":{"name":"4KiB","size_bytes":4096},)"
      R"("tiers":["STANDARD","COLD"],"initial_tier":"STANDARD",)"
      R"("windows":{"train_start":0,"split":5,"end":10},"candidates":[{)"
      R"("id":"a=0.5;t=0.5;m=0","alpha":0.5,"theta":[0.5],"min_object_size_bytes":0,)"
      R"("is_baseline":true,"feasible":false,"violation":10.0,"feasible_test":false,)"
      R"("train":{"total":100,"storage":100,"access":0,"move":0,"eval":0,"cold_access_ratio":[0.1],)"
      R"("mean_latency_ms":0,"transitions":{},"eval_jobs":0,"tier_fraction":null,"ratio_to_opt":null},)"
      R"("test":{"total":50,"storage":50,"access":0,"move":0,"eval":0,"cold_access_ratio":[0.1],)"
      R"("mean_latency_ms":0,"transitions":{},"eval_jobs":0,"tier_fraction":null,"ratio_to_opt":null},)"
      R"("layer_a":{"train":{"total":100,"storage":100,"access":0,"move":0,"eval":0,"cold_access_ratio":[0.1],)"
      R"("mean_latency_ms":0,"transitions":{},"eval_jobs":0,"tier_fraction":[0.8,0.2],"ratio_to_opt":null},)"
      R"("test":{"total":50,"storage":50,"access":0,"move":0,"eval":0,"cold_access_ratio":[0.1],)"
      R"("mean_latency_ms":0,"transitions":{},"eval_jobs":0,"tier_fraction":[0.8,0.2],"ratio_to_opt":null}},)"
      R"("delta_total_train":0,"delta_total_test":0,"jobs_by_path":{"recalc":1},)"
      R"("final_tier_fraction":[0.8,0.2],"by_class":{}}]})";
  const auto full_path = inf_dir / "full.json";
  write_bytes(full_path, full_json);

  const auto prop_res = run_sim({"propose", "--experiment", exp_path, "--category", "4KiB",
                                 "--full", full_path.string(), "--out-dir", inf_dir.string()});
  EXPECT_EQ(prop_res.exit_code, 1);
  EXPECT_EQ(prop_res.stdout_text, "");
  EXPECT_EQ(prop_res.stderr_text,
            "error: propose: write proposal: stale proposed_policy.json exists in " +
                inf_dir.string() + "\n");
}

TEST(Cli, FailsClosedOnUnwritableOutputsAndCorruptedInputs) {
  PipelineSetup s;
  init_pipeline(s);
  const auto blocker = s.root.path() / "blocker_file";
  write_bytes(blocker, "i_am_a_file");
  const std::string bad = (blocker / "child_output").string();

  const std::vector<std::pair<std::string, std::vector<std::string>>> cases = {
      {"gen", {"gen", "--config", s.tiny_config.string(), "--out-dir", bad}},
      {"opt", {"opt", "--experiment", s.exp_path.string(), "--category", "4KiB", "--out", bad}},
      {"sweep",
       {"sweep", "--experiment", s.exp_path.string(), "--category", "4KiB", "--opt",
        s.opt_path.string(), "--out", bad}},
      {"simulate",
       {"simulate", "--experiment", s.exp_path.string(), "--category", "4KiB", "--sweep",
        s.sweep_path.string(), "--opt", s.opt_path.string(), "--out", bad}},
      {"propose",
       {"propose", "--experiment", s.exp_path.string(), "--category", "4KiB", "--full",
        s.full_path.string(), "--out-dir", bad}},
      {"recency",
       {"recency", "--experiment", s.exp_path.string(), "--category", "4KiB", "--opt",
        s.opt_path.string(), "--out", bad}},
      {"report", {"report", "--run-dir", s.run_dir.string(), "--out", bad}},
      {"run",
       {"run", "--experiment", s.exp_path.string(), "--out-dir", bad, "--run-id", "RUN_FAIL"}},
  };
  for (const auto& [cmd, args] : cases) {
    const auto before = take_snapshot(s.root.path());
    const auto res = run_sim(args);
    ASSERT_EQ(res.exit_code, 1) << cmd;
    EXPECT_EQ(res.stdout_text, "") << cmd;
    std::string trimmed = res.stderr_text;
    while (!trimmed.empty() && (trimmed.back() == '\n' || trimmed.back() == '\r')) {
      trimmed.pop_back();
    }
    EXPECT_EQ(std::count(trimmed.begin(), trimmed.end(), '\n'), 0) << cmd << ": " << trimmed;
    EXPECT_TRUE(trimmed.starts_with("error: " + cmd)) << cmd << ": " << trimmed;
    if (cmd == "gen") {
      EXPECT_TRUE(trimmed.starts_with("error: gen: failed to create out-dir " + bad)) << trimmed;
    }
    EXPECT_NE(trimmed.find(bad), std::string::npos) << cmd << ": " << trimmed;
    const auto after = take_snapshot(s.root.path());
    EXPECT_EQ(before.dirs, after.dirs) << cmd;
    EXPECT_EQ(before.files, after.files) << cmd;
  }

  const auto sweep_raw = read_bytes(s.sweep_path);
  const auto trunc_path = s.root.path() / "truncated_sweep.json";
  write_bytes(trunc_path, sweep_raw.substr(0, sweep_raw.size() / 2));
  const auto dummy_out = s.root.path() / "dummy_sim_out.json";
  const auto trunc_res =
      run_sim({"simulate", "--experiment", s.exp_path.string(), "--category", "4KiB", "--sweep",
               trunc_path.string(), "--opt", s.opt_path.string(), "--out", dummy_out.string()});
  EXPECT_EQ(trunc_res.exit_code, 1);
  EXPECT_TRUE(trunc_res.stderr_text.starts_with("error: simulate: failed to read sweep.json:"))
      << trunc_res.stderr_text;
  EXPECT_FALSE(std::filesystem::exists(dummy_out));
}

TEST(Cli, WritesOnlyInsideDesignatedOutputTarget) {
  PipelineSetup s;
  init_pipeline(s, false, /*use_go_trace=*/true);

  struct TargetCase {
    std::string cmd;
    std::filesystem::path target;
    bool is_dir;
    std::vector<std::string> args;
    std::string expected_stderr;
  };

  const auto rep_target = s.root.path() / "t_report.md";
  const auto run_target = s.root.path() / "t_run";
  const std::vector<TargetCase> cases = {
      {"gen",
       s.root.path() / "t_gen",
       true,
       {"gen", "--config", s.tiny_config.string(), "--out-dir", (s.root.path() / "t_gen").string()},
       "gen: created 50 objects across 20 days\n"},
      {"opt",
       s.root.path() / "t_opt.json",
       false,
       {"opt", "--experiment", s.exp_path.string(), "--category", "4KiB", "--out",
        (s.root.path() / "t_opt.json").string()},
       "opt: train_total=45.319 test_total=36.9197 full_total=82.2387\n"},
      {"sweep",
       s.root.path() / "t_sweep.json",
       false,
       {"sweep", "--experiment", s.exp_path.string(), "--category", "4KiB", "--opt",
        s.opt_path.string(), "--out", (s.root.path() / "t_sweep.json").string()},
       "sweep: evaluated 2 alphas, top_k candidates=2\n"},
      {"simulate",
       s.root.path() / "t_full.json",
       false,
       {"simulate", "--experiment", s.exp_path.string(), "--category", "4KiB", "--sweep",
        s.sweep_path.string(), "--opt", s.opt_path.string(), "--out",
        (s.root.path() / "t_full.json").string()},
       "simulate: completed 3 candidates\n"},
      {"propose",
       s.root.path() / "t_propose",
       true,
       {"propose", "--experiment", s.exp_path.string(), "--category", "4KiB", "--full",
        s.full_path.string(), "--out-dir", (s.root.path() / "t_propose").string()},
       "propose: status=FEASIBLE chosen_id=a=0.3;t=0.2,0.1;m=0 pareto=1\n"},
      {"recency",
       s.root.path() / "t_recency.json",
       false,
       {"recency", "--experiment", s.exp_path.string(), "--category", "4KiB", "--opt",
        s.opt_path.string(), "--out", (s.root.path() / "t_recency.json").string()},
       "recency: category=4KiB train_total=45.319 test_total=36.9197\n"},
      {"report",
       rep_target,
       false,
       {"report", "--run-dir", s.run_dir.string(), "--out", rep_target.string()},
       ""},
      {"run",
       run_target,
       true,
       {"run", "--experiment", s.exp_path.string(), "--out-dir", run_target.string(), "--run-id",
        "RUN_TARGET"},
       "run: complete, run_id=RUN_TARGET out_dir=" + run_target.string() + " categories=1\n"},
  };
  for (const auto& c : cases) {
    const auto before = take_snapshot(s.root.path());
    const auto res = run_sim(c.args);
    ASSERT_EQ(res.exit_code, 0) << c.cmd << ": " << res.stderr_text;
    EXPECT_EQ(res.stdout_text, "") << c.cmd;
    ASSERT_TRUE(std::filesystem::exists(c.target)) << c.cmd << ": missing " << c.target;
    if (c.cmd == "report") {
      EXPECT_EQ(res.stderr_text, "report: wrote report to " + c.target.string() + " (" +
                                     std::to_string(std::filesystem::file_size(c.target)) +
                                     " bytes)\n");
    } else {
      EXPECT_EQ(res.stderr_text, c.expected_stderr) << c.cmd;
    }
    const auto after = take_snapshot(s.root.path());
    const std::string target_rel = std::filesystem::relative(c.target, s.root.path()).string();
    for (const auto& [rel, hash] : after.files) {
      const auto it = before.files.find(rel);
      if (it == before.files.end()) {
        if (c.is_dir) {
          EXPECT_TRUE(rel.starts_with(target_rel + "/")) << c.cmd << ": " << rel;
        } else {
          EXPECT_EQ(rel, target_rel) << c.cmd;
        }
      } else {
        EXPECT_EQ(it->second, hash) << c.cmd << ": modified " << rel;
      }
    }
    for (const auto& [rel, hash] : before.files) {
      (void)hash;
      EXPECT_TRUE(after.files.contains(rel)) << c.cmd << ": deleted " << rel;
    }
    for (const auto& rel : after.dirs) {
      if (!before.dirs.contains(rel)) {
        EXPECT_TRUE(rel == target_rel || rel.starts_with(target_rel + "/")) << c.cmd << ": " << rel;
      }
    }
  }
}

}  // namespace
}  // namespace tiering::algo
