// SPDX-License-Identifier: LGPL-2.1-or-later
#include <chrono>
#include <expected>
#include <filesystem>
#include <format>
#include <iostream>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "artifact_codec.h"
#include "cli.h"
#include "flags.h"
#include "tiering/algo/aggregate.h"
#include "tiering/algo/artifact.h"
#include "tiering/algo/config.h"
#include "tiering/algo/cost.h"
#include "tiering/algo/fast.h"
#include "tiering/algo/fullsim.h"
#include "tiering/algo/gen.h"
#include "tiering/algo/recency.h"
#include "tiering/algo/report.h"
#include "tiering/algo/trace.h"
#include "tiering/error.h"

namespace tiering::algo::cli {
namespace {
namespace fs = std::filesystem;

Result<void> mkdirs(const Path& dir, std::string_view name) {
  if (auto ok = artifact_detail::mkdir_all(dir); !ok) {
    return fail(ErrorKind::kInvalid, std::format("create {}: {}", name, ok.error().message),
                ok.error().code);
  }
  return {};
}

Result<void> log_step(const Path& dir, const std::string& file, std::string_view text) {
  if (auto ok = write_text(dir / file, text, 0644); !ok) {
    return context("write " + file, ok.error());
  }
  return {};
}

Result<void> generate(Experiment& exp, const Path& out) {
  const auto dir = out / "trace";
  if (auto ok = mkdirs(dir, "trace dir"); !ok) {
    return ok;
  }
  auto cfg = load_generator_config(exp.resolved_gen_config);
  if (!cfg) {
    return context("load gen config", cfg.error());
  }

  // The generator streams directly into its destination. Publish only closed
  // files.
  struct Staging {
    explicit Staging(Path dir) : path(std::move(dir)) {}

    Staging(const Staging&) = delete;
    Staging(Staging&&) = delete;
    Staging& operator=(const Staging&) = delete;
    Staging& operator=(Staging&&) = delete;
    Path path;

    ~Staging() {
      std::error_code ignored;
      fs::remove_all(path, ignored);
    }
  };

  const auto temp = dir / ".pending";
  std::error_code ec;
  if (!fs::create_directory(temp, ec)) {
    return fail(ErrorKind::kInvalid,
                "generate trace: " + (ec ? ec.message() : std::string("staging directory exists")));
  }
  const Staging staged{temp};
  auto meta = generate_trace(cfg->config, cfg->sha256, staged.path);
  if (!meta) {
    return context("generate trace", meta.error());
  }
  for (const auto* file : {"trace.csv.gz", "trace.meta.json"}) {
    fs::rename(staged.path / file, dir / file, ec);
    if (ec) {
      return fail(ErrorKind::kInvalid, "generate trace: " + ec.message());
    }
  }
  exp.resolved_trace = (dir / "trace.csv.gz").string();
  return log_step(out / "logs", "gen.log",
                  std::format("step: gen\nconfig: {}\nseed: {}\nobjects: "
                              "{}\ndays: {}\nsha256: {}\n",
                              exp.resolved_gen_config, cfg->config.seed, cfg->config.n_objects,
                              meta->n_days, meta->trace_sha256));
}

std::string sweep_log(const SweepData& sw) {
  const auto& g = sw.theta_grid;
  auto text = std::format("grid: min={:.6g} max={:.6g} rel_step={:.6g} points={}\n", g.min, g.max,
                          g.rel_step, g.values.size());
  for (const auto& a : sw.alphas) {
    const auto& c = a.counts;
    const auto& r = a.out_of_range;
    text += std::format(
        "alpha={:.6g} records_train={} records_test={} "
        "pairs_train={} pairs_test={} zero={} "
        "below_min={} above_max={} cd_pair_visits={}\n",
        a.alpha, c.records_train, c.records_test, c.pairs_train, c.pairs_test, r.zero, r.below_min,
        r.above_max, a.cd ? std::to_string(a.cd->pair_visits) : "-");
    if (r.below_min + r.above_max > 0) {
      text += std::format("WARN out_of_range alpha={:.6g} below_min={} above_max={}\n", a.alpha,
                          r.below_min, r.above_max);
    }
  }
  return text;
}

Result<void> category_steps(const Inputs& in, const Path& dir, const Path& logs,
                            std::span<const double> grid, const RecencyConfig& cfg) {
  const auto& cat = in.category;
  const auto& n = cat.name;
  const auto& w = in.windows;
  auto lower = compute_opt(in, dir / "opt.json");
  if (!lower) {
    return context("opt", lower.error());
  }
  if (auto ok =
          log_step(logs, "opt.log",
                   std::format("step: opt\ncategory: {}\nsize_bytes: {}\nobjects: {}\nwindows: "
                               "train=[{},{}) test=[{},{}) full=[{},{})\ntrain_total: "
                               "{:.6g}\ntest_total: {:.6g}\nfull_total: {:.6g}\n",
                               n, cat.size_bytes, in.data.objects.size(), w.train_start, w.split,
                               w.split, w.end, w.train_start, w.end, lower->train.total,
                               lower->test.total, lower->full.total));
      !ok) {
    return ok;
  }
  auto sw = compute_sweep(in, *lower, grid, dir / "sweep.json");
  if (!sw) {
    return context("sweep", sw.error());
  }
  if (auto ok = log_step(logs, "sweep.log", sweep_log(*sw)); !ok) {
    return ok;
  }
  auto full = execute_simulate(in.exp, in.data, in.model, in.policy, w, *sw, *lower, {}, cat,
                               dir / "full.json");
  if (!full) {
    return context("simulate", full.error());
  }
  if (auto ok = log_step(logs, "simulate.log",
                         std::format("step: simulate\ncategory: "
                                     "{}\ncandidates_simulated: {}\ntiers: {}\n",
                                     n, full->candidates.size(), full->tiers.size()));
      !ok) {
    return ok;
  }
  auto proposal = propose(&in.exp, *full, in.policy);
  if (!proposal) {
    return context("propose", proposal.error());
  }
  const auto& p = proposal->data;
  const auto& policy = proposal->policy;
  if (auto ok = write_proposal(dir, p, policy ? &*policy : nullptr); !ok) {
    return context("write proposal", ok.error());
  }
  if (auto ok = log_step(logs, "propose.log",
                         std::format("step: propose\ncategory: {}\nstatus: "
                                     "{}\nchosen_id: {}\npareto_count: {}\n",
                                     n, p.status, p.chosen_id.value_or("none"), p.pareto.size()));
      !ok) {
    return ok;
  }
  auto rec = compute_recency(in, *lower, cfg);
  if (!rec) {
    return context("recency", rec.error());
  }
  if (auto ok = write_artifact(dir / "recency.json", *rec); !ok) {
    return context("write recency.json", ok.error());
  }
  std::string idle;
  for (auto d : cfg.idle_days) {
    if (!idle.empty()) {
      idle += ',';
    }
    idle += std::to_string(d);
  }
  return log_step(
      logs, "recency.log",
      std::format("step: recency\ncategory: {}\nidle_days: {}\nmin_object_size_bytes: "
                  "{}\ntrain_total: {:.6g}\ntest_total: {:.6g}\n",
                  n, idle, cfg.min_object_size_bytes, rec->train.total, rec->test.total));
}

Result<void> evaluate(Inputs& in, const Path& out, const RecencyConfig& cfg) {
  const auto& exp = in.exp;
  auto trace = load_trace(exp.resolved_trace, exp.max_objects);
  if (!trace) {
    return context("load trace", trace.error());
  }
  auto windows = compute_windows(exp, trace->meta);
  if (!windows) {
    return context("resolve windows", windows.error());
  }
  in.windows = *windows;
  auto first = build_dataset(*trace, exp.size_categories.front().size_bytes);
  if (!first) {
    return context("build dataset for summary", first.error());
  }
  in.data = std::move(*first);
  auto summary = generate_trace_summary(in.data, in.windows);
  if (!summary) {
    return context("generate trace summary", summary.error());
  }
  if (auto ok = write_artifact(out / "trace_summary.json", *summary); !ok) {
    return context("write trace_summary.json", ok.error());
  }
  for (const auto& tier : in.policy.tiers) {
    in.tiers.push_back(tier.storage_class);
  }
  auto payback = generate_payback_data(in.model, in.tiers, exp.size_categories);
  if (auto ok = write_artifact(out / "payback.json", payback); !ok) {
    return context("write payback.json", ok.error());
  }
  auto grid = fast::build_theta_grid(exp.theta_grid, in.policy);
  if (!grid) {
    return context("build theta grid", grid.error());
  }
  for (const auto& cat : exp.size_categories) {
    const auto dir = out / "categories" / cat.name;
    const auto logs = out / "logs" / cat.name;
    if (auto ok = mkdirs(dir, "category dir " + cat.name); !ok) {
      return ok;
    }
    if (auto ok = mkdirs(logs, "category logs dir " + cat.name); !ok) {
      return ok;
    }
    const auto prefix = "run [" + cat.name + "]";
    if (&cat != &exp.size_categories.front()) {
      auto data = build_dataset(*trace, cat.size_bytes);
      if (!data) {
        return context(prefix + ": build dataset", data.error());
      }
      in.data = std::move(*data);
    }
    in.category = cat;
    if (auto ok = category_steps(in, dir, logs, *grid, cfg); !ok) {
      return context(prefix, ok.error());
    }
    in.data = Dataset{};
  }
  return {};
}

Result<void> check_empty(const Path& dir) {
  std::error_code ec;
  const fs::directory_iterator entries(dir, ec);
  if (ec && ec != std::errc::no_such_file_or_directory) {
    return fail(ErrorKind::kInvalid,
                std::format("read out-dir {}: {}", dir.string(), ec.message()));
  }
  if (entries != fs::directory_iterator{}) {
    return fail(ErrorKind::kInvalid, "out-dir " + dir.string() + " is not empty");
  }
  return {};
}

Result<void> prepare(const Path& raw_out, const Path& out, std::string& id) {
  if (auto ok = check_empty(raw_out); !ok) {
    return ok;
  }
  // Also reject a cleaned destination that already holds files (for example via symlink/..).
  if (out != raw_out) {
    if (auto ok = check_empty(out); !ok) {
      return ok;
    }
  }
  if (id.empty()) {
    id = std::format("{:%Y%m%dT%H%M%SZ}",
                     std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now()));
  }
  if (id.size() > 64 || id.find_first_not_of("0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmno"
                                             "pqrstuvwxyz._-") != std::string::npos) {
    return fail(ErrorKind::kInvalid,
                "invalid run-id " + quote(id) + ": must match ^[0-9A-Za-z._-]{1,64}$");
  }
  if (auto ok = mkdirs(out, "out-dir"); !ok) {
    return ok;
  }
  return mkdirs(out / "logs", "logs dir");
}
}  // namespace

Result<void> run(int argc, char** argv) {
  tools::Flags flags{
      {"experiment", {"", "path to experiment.json"}},
      {"out-dir", {"", "output directory for run artifacts"}},
      {"run-id", {"", "optional deterministic run ID"}},
      {"recency-idle-days", {"30,90", "comma-separated idle days for recency baseline"}},
      {"recency-min-size-bytes",
       {"131072", "min object size in bytes for recency baseline", "int"}}};
  if (auto ok = tools::parse_flags_checked(argc, argv, flags); !ok) {
    return ok;
  }
  const auto& path = flags.at("experiment").value;
  const auto& output = flags.at("out-dir").value;
  if (path.empty() || output.empty()) {
    return fail(ErrorKind::kInvalid, "both --experiment and --out-dir must be specified");
  }
  auto cfg = parse_recency(flags, "recency-");
  if (!cfg) {
    return std::unexpected(cfg.error());
  }
  if (cfg->min_object_size_bytes < 0) {
    return fail(ErrorKind::kInvalid, std::format("--recency-min-size-bytes cannot be negative ({})",
                                                 cfg->min_object_size_bytes));
  }
  auto exp = experiment(path, "");
  if (!exp) {
    return std::unexpected(exp.error());
  }
  auto policy = load_base(exp->resolved_base_policy);
  if (!policy) {
    return context("load base policy", policy.error());
  }
  if (auto ok = validate_recency_config(*cfg, static_cast<int>(policy->tiers.size())); !ok) {
    return context("invalid recency config", ok.error());
  }
  auto id = flags.at("run-id").value;
  const Path raw_out(output);
  const Path out = raw_out.lexically_normal();
  if (auto ok = prepare(raw_out, out, id); !ok) {
    return ok;
  }
  if (!exp->generator_config.empty()) {
    if (auto ok = generate(*exp, out); !ok) {
      return ok;
    }
  }
  auto model = load_cost_model(exp->resolved_cost);
  if (!model) {
    return context("load cost model", model.error());
  }
  if (auto ok = validate_against_policy(*model, *policy); !ok) {
    return context("cost model mismatch with policy", ok.error());
  }
  auto manifest = generate_manifest(id, path, *exp, *model, *policy,
                                    Path(exp->resolved_trace).parent_path() / "trace.meta.json");
  if (!manifest) {
    return context("generate manifest", manifest.error());
  }
  if (auto ok = write_artifact(out / "manifest.json", *manifest); !ok) {
    return context("write manifest.json", ok.error());
  }
  Inputs in;
  in.exp = std::move(*exp);
  in.policy = std::move(*policy);
  in.model = std::move(*model);
  if (auto ok = evaluate(in, out, *cfg); !ok) {
    return ok;
  }
  auto md = generate_markdown_report(out);
  if (!md) {
    return context("report step", md.error());
  }
  const auto report_path = out / "report.md";
  if (auto ok = write_text(report_path, *md); !ok) {
    return context("write report.md", ok.error());
  }
  if (auto ok = log_step(out / "logs", "report.log",
                         std::format("step: report\noutput: {}\nsize_bytes: {}\nstatus: complete\n",
                                     report_path.string(), md->size()));
      !ok) {
    return ok;
  }
  std::cerr << "run: complete, run_id=" << id << " out_dir=" << output
            << " categories=" << in.exp.size_categories.size() << "\n";
  return {};
}
}  // namespace tiering::algo::cli
