// SPDX-License-Identifier: LGPL-2.1-or-later
#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <format>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "report_internal.h"
#include "tiering/algo/artifact.h"
#include "tiering/algo/report.h"
#include "tiering/error.h"

namespace tiering::algo {
namespace report_detail {

// Matches Go's fmt.Sprintf("%.6g", v) while rendering NaN and infinity as "-".
std::string fmt_float_g6(double v) {
  if (!std::isfinite(v)) {
    return "-";
  }
  std::string out;
  if (std::signbit(v)) {
    out.push_back('-');
    v = -v;
  }
  if (v == 0.0) {
    out.push_back('0');
    return out;
  }

  std::array<char, 64> buf{};
  const auto res =
      std::to_chars(buf.data(), buf.data() + buf.size(), v, std::chars_format::scientific, 5);
  const std::string_view sci(buf.data(), static_cast<std::size_t>(res.ptr - buf.data()));
  const std::size_t e_pos = sci.find('e');
  int exp = 0;
  std::from_chars(sci.data() + e_pos + 1 + (sci[e_pos + 1] == '+' ? 1 : 0), sci.data() + sci.size(),
                  exp);

  std::array<char, 16> digits{};
  std::size_t ndigits = 0;
  for (std::size_t i = 0; i < e_pos; ++i) {
    if (sci[i] != '.') {
      digits[ndigits++] = sci[i];
    }
  }
  while (ndigits > 1 && digits[ndigits - 1] == '0') {
    --ndigits;
  }

  if (exp < -4 || exp >= 6) {
    out.push_back(digits[0]);
    if (ndigits > 1) {
      out.push_back('.');
      out.append(digits.data() + 1, ndigits - 1);
    }
    out.push_back('e');
    out.push_back(exp < 0 ? '-' : '+');
    const int abs_exp = exp < 0 ? -exp : exp;
    if (abs_exp < 10) {
      out.push_back('0');
    }
    std::array<char, 16> exp_buf{};
    const auto exp_res = std::to_chars(exp_buf.data(), exp_buf.data() + exp_buf.size(), abs_exp);
    out.append(exp_buf.data(), static_cast<std::size_t>(exp_res.ptr - exp_buf.data()));
    return out;
  }

  if (exp < 0) {
    out.append("0.");
    out.append(static_cast<std::size_t>(-exp - 1), '0');
    out.append(digits.data(), ndigits);
  } else {
    const auto int_digits = static_cast<std::size_t>(exp) + 1U;
    if (int_digits >= ndigits) {
      out.append(digits.data(), ndigits);
      out.append(int_digits - ndigits, '0');
    } else {
      out.append(digits.data(), int_digits);
      out.push_back('.');
      out.append(digits.data() + int_digits, ndigits - int_digits);
    }
  }
  return out;
}

namespace {

std::string fmt_float_opt(const std::optional<double>& v) {
  return v.has_value() ? fmt_float_g6(*v) : "-";
}

std::string fmt_bool(bool v) { return v ? "true" : "false"; }

std::string fmt_float_slice(const std::vector<double>& vals) {
  if (vals.empty()) {
    return "-";
  }
  std::string out = "[";
  for (std::size_t i = 0; i < vals.size(); ++i) {
    if (i > 0) {
      out += ", ";
    }
    out += fmt_float_g6(vals[i]);
  }
  out.push_back(']');
  return out;
}

// Matches Go's %v format for []int64 (space-separated inside brackets).
std::string fmt_int_slice(const std::vector<std::int64_t>& vals) {
  std::string out = "[";
  for (std::size_t i = 0; i < vals.size(); ++i) {
    if (i > 0) {
      out.push_back(' ');
    }
    out += std::to_string(vals[i]);
  }
  out.push_back(']');
  return out;
}

std::string sum_transitions(const std::optional<std::map<std::string, std::int64_t>>& m) {
  if (!m.has_value()) {
    return "-";
  }
  std::uint64_t sum = 0;  // Counts come from a file, so the sum must wrap without UB.
  for (const auto& [k, v] : *m) {
    (void)k;
    sum += static_cast<std::uint64_t>(v);
  }
  return std::to_string(std::bit_cast<std::int64_t>(sum));
}

std::string trim_right_crlf(std::string_view s) {
  while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) {
    s.remove_suffix(1);
  }
  return std::string(s);
}

void render_metadata_and_payback(std::string& out, const LoadedRunArtifacts& run) {
  const auto& m = run.manifest;
  if (m.cost_example) {
    out += "# COST MODEL IS AN EXAMPLE — RESULTS ARE NOT A RECOMMENDATION\n\n";
  }
  out += "# Storage Tiering Simulation Report\n\n";
  out += "## 1. Run Metadata\n\n";
  out += std::format("- **Run ID**: `{}`\n", m.run_id);
  out += std::format("- **Simulator Revision**: `{}`\n", m.simulator_revision);
  if (m.vcs_modified.has_value()) {
    out += std::format("- **VCS Modified**: `{}`\n", fmt_bool(*m.vcs_modified));
  } else {
    out += "- **VCS Modified**: -\n";
  }
  out += std::format("- **Compiler**: `{}`\n", m.compiler);
  out += std::format("- **Cost Source**: `{}` (Unit: `{}`, Note: `{}`)\n", m.cost_source,
                     m.cost_unit, m.cost_unit_note);
  out += "\n### Input Artifacts\n\n| Input | SHA256 |\n|---|---|\n";
  for (const auto& [key, item] : m.inputs) {
    out += std::format("| `{}` | `{}` |\n", key, item.sha256);
  }
  out.push_back('\n');

  out += "## 2. Payback Horizon Analysis\n\n";
  out +=
      "| Category | Size | From→To | Move (cu) | Move per GiB | Saving per day | Payback days |\n";
  out += "|---|---|---|---|---|---|---|\n";
  for (const auto& row : run.payback.rows) {
    const std::string pb_str = row.payback_days.has_value() ? fmt_float_g6(*row.payback_days) : "∞";
    out +=
        std::format("| {} | {} | {}→{} | {} | {} | {} | {} |\n", row.category, row.size_bytes,
                    row.from, row.to, fmt_float_g6(row.move_cost),
                    fmt_float_g6(row.move_cost_per_gib), fmt_float_g6(row.saving_per_day), pb_str);
  }
  out.push_back('\n');
}

void render_trace_summary(std::string& out, const TraceSummaryData& ts) {
  out += "## 3. Trace Summary\n\n";
  out += "| Metric | Value |\n|---|---|\n";
  out += std::format("| Objects | {} |\n", ts.n_objects);
  out += std::format("| Days | {} |\n", ts.n_days);
  out += std::format("| Windows (Train/Test) | [{}, {}) / [{}, {}) |\n", ts.windows.train_start,
                     ts.windows.split, ts.windows.split, ts.windows.end);
  out += std::format("| Total Accesses | {} |\n", ts.total_accesses);
  out += std::format("| Accesses (Warmup) | {} |\n", ts.accesses_by_window.warmup);
  out += std::format("| Accesses (Train) | {} |\n", ts.accesses_by_window.train);
  out += std::format("| Accesses (Test) | {} |\n", ts.accesses_by_window.test);
  out += std::format("| Put-Only Objects | {} |\n", ts.put_only_objects);
  out += std::format("| Max Daily Count | {} |\n", ts.max_daily_count);
  out.push_back('\n');

  if (!ts.class_counts.empty()) {
    out += "### Class Breakdown\n\n| Class | Objects | Accesses |\n|---|---|---|\n";
    for (const auto& [cls, count] : ts.class_counts) {
      const auto acc_it = ts.accesses_by_class.find(cls);
      const std::int64_t accesses = (acc_it == ts.accesses_by_class.end()) ? 0 : acc_it->second;
      out += std::format("| {} | {} | {} |\n", cls, count, accesses);
    }
    out.push_back('\n');
  }
}

void render_category_overview_and_recency(std::string& out, const LoadedRunArtifacts& run) {
  out += "## 4. Size Category Summary\n\n";
  out +=
      "| Category | Size | OPT train | OPT test | Baseline train | Baseline test | Status | "
      "Chosen id | Chosen train | Chosen test | Chosen ratio train | Chosen ratio test | "
      "Train ties |\n";
  out += "|---|---|---|---|---|---|---|---|---|---|---|---|---|\n";
  for (const auto& ca : run.categories) {
    CandidateB base_cand;
    for (const auto& c : ca.full.candidates) {
      if (c.is_baseline) {
        base_cand = c;
        break;
      }
    }
    std::string chosen_id = "-";
    std::string chosen_train = "-";
    std::string chosen_test = "-";
    std::string chosen_ratio_train = "-";
    std::string chosen_ratio_test = "-";
    std::string train_ties = "-";
    if (ca.proposal.chosen.has_value()) {
      const auto& ch = *ca.proposal.chosen;
      chosen_id = ca.proposal.chosen_id.value_or("-");
      chosen_train = fmt_float_g6(ch.train.total);
      chosen_test = fmt_float_g6(ch.test.total);
      if (ca.opt.train.total > 0.0) {
        chosen_ratio_train = fmt_float_g6(ch.train.total / ca.opt.train.total);
      }
      if (ca.opt.test.total > 0.0) {
        chosen_ratio_test = fmt_float_g6(ch.test.total / ca.opt.test.total);
      }
      if (ca.proposal.train_ties_with_chosen.has_value()) {
        train_ties = std::to_string(*ca.proposal.train_ties_with_chosen);
      }
    }
    out += std::format(
        "| {} | {} | {} | {} | {} | {} | {} | `{}` | {} | {} | {} | {} | {} |\n", ca.cat.name,
        ca.cat.size_bytes, fmt_float_g6(ca.opt.train.total), fmt_float_g6(ca.opt.test.total),
        fmt_float_g6(base_cand.train.total), fmt_float_g6(base_cand.test.total), ca.proposal.status,
        chosen_id, chosen_train, chosen_test, chosen_ratio_train, chosen_ratio_test, train_ties);
  }
  out.push_back('\n');

  if (run.recency_count != run.categories.size() || run.categories.empty()) {
    return;
  }
  const auto& first_rec = run.categories[0].recency.value_or(RecencyData{});
  out += "## 4a. EWMA vs Recency Baseline (AWS Intelligent-Tiering)\n\n";
  out += std::format("Recency baseline: `idle_days` = {}, `min_object_size_bytes` = {}.\n\n",
                     fmt_int_slice(first_rec.idle_days), first_rec.min_object_size_bytes);
  out +=
      "Recency moves an object to tier j once it has not been accessed for `idle_days[j-1]` "
      "consecutive days and returns it to the first tier the day after any access; objects smaller "
      "than `min_object_size_bytes` never move. Move costs come from the cost model; the "
      "Intelligent-Tiering monitoring fee and its free tier moves are not modelled. The Archive "
      "Access and Deep Archive Access tiers, which do not give instant access, are not simulated, "
      "and the simulator simplifications in README §7 apply to both policies. EWMA is the "
      "candidate chosen on the train window (`proposal.json`); its test numbers are out-of-sample, "
      "while recency has no fitted parameters.\n\n";

  const auto render_window = [&](std::string_view title, bool is_test) {
    out += std::format("#### {} window\n\n", title);
    out +=
        "| Category | OPT | EWMA | Recency | Recency / EWMA | EWMA ratio to OPT | Recency ratio "
        "to OPT | EWMA moves | Recency moves | EWMA feasible | Recency feasible | "
        "Recency cold ratio |\n";
    out += "|---|---|---|---|---|---|---|---|---|---|---|---|\n";
    for (const auto& ca : run.categories) {
      const auto& rec = ca.recency.value_or(RecencyData{});
      const double opt_total = is_test ? ca.opt.test.total : ca.opt.train.total;
      const auto& rec_win = is_test ? rec.test : rec.train;
      const double rec_total = rec_win.total;
      std::string ewma_str = "-";
      std::string rec_over_ewma = "-";
      std::string ewma_ratio = "-";
      std::string ewma_moves = "-";
      std::string ewma_feas = "-";
      if (ca.proposal.chosen.has_value()) {
        const auto& ch = *ca.proposal.chosen;
        const auto& ch_win = is_test ? ch.test : ch.train;
        ewma_str = fmt_float_g6(ch_win.total);
        if (ch_win.total > 0.0) {
          rec_over_ewma = fmt_float_g6(rec_total / ch_win.total);
        }
        if (opt_total > 0.0) {
          ewma_ratio = fmt_float_g6(ch_win.total / opt_total);
        }
        ewma_moves = sum_transitions(ch_win.transitions);
        ewma_feas = fmt_bool(is_test ? ch.feasible_test : ch.feasible);
      }
      const std::string rec_ratio = opt_total > 0.0 ? fmt_float_g6(rec_total / opt_total) : "-";
      out += std::format("| {} | {} | {} | {} | {} | {} | {} | {} | {} | {} | {} | {} |\n",
                         ca.cat.name, fmt_float_g6(opt_total), ewma_str, fmt_float_g6(rec_total),
                         rec_over_ewma, ewma_ratio, rec_ratio, ewma_moves,
                         sum_transitions(rec_win.transitions), ewma_feas,
                         fmt_bool(is_test ? rec.feasible_test : rec.feasible),
                         fmt_float_slice(rec_win.cold_access_ratio));
    }
    out.push_back('\n');
  };
  render_window("Test", /*is_test=*/true);
  render_window("Train", /*is_test=*/false);
}

void render_cand_class_rows(std::string& out, std::string_view label, const CandidateB& cand) {
  for (const auto& [cls, cm] : cand.by_class) {
    out += std::format("| {} | {} | Train | {} | {} | {} | {} | {} | {} | {} |\n", label, cls,
                       fmt_float_g6(cm.train.total), fmt_float_g6(cm.train.storage),
                       fmt_float_g6(cm.train.access), fmt_float_g6(cm.train.move),
                       fmt_float_g6(cm.train.eval), fmt_float_slice(cm.train.cold_access_ratio),
                       fmt_float_g6(cm.train.mean_latency_ms));
    out += std::format("| {} | {} | Test | {} | {} | {} | {} | {} | {} | {} |\n", label, cls,
                       fmt_float_g6(cm.test.total), fmt_float_g6(cm.test.storage),
                       fmt_float_g6(cm.test.access), fmt_float_g6(cm.test.move),
                       fmt_float_g6(cm.test.eval), fmt_float_slice(cm.test.cold_access_ratio),
                       fmt_float_g6(cm.test.mean_latency_ms));
  }
}

void render_category_detail(std::string& out, const CategoryArtifacts& ca) {
  out += std::format("## Category {} ({} bytes)\n\n", ca.cat.name, ca.cat.size_bytes);
  out += "### Offline Optimal (OPT)\n\n";
  out += "| Window | Total | Storage | Access | Move | Transitions |\n|---|---|---|---|---|---|\n";
  out += std::format("| Train | {} | {} | {} | {} | {} |\n", fmt_float_g6(ca.opt.train.total),
                     fmt_float_g6(ca.opt.train.storage), fmt_float_g6(ca.opt.train.access),
                     fmt_float_g6(ca.opt.train.move), ca.opt.train.transitions);
  out += std::format("| Test | {} | {} | {} | {} | {} |\n", fmt_float_g6(ca.opt.test.total),
                     fmt_float_g6(ca.opt.test.storage), fmt_float_g6(ca.opt.test.access),
                     fmt_float_g6(ca.opt.test.move), ca.opt.test.transitions);
  out += std::format("| Full | {} | {} | {} | {} | {} |\n\n", fmt_float_g6(ca.opt.full.total),
                     fmt_float_g6(ca.opt.full.storage), fmt_float_g6(ca.opt.full.access),
                     fmt_float_g6(ca.opt.full.move), ca.opt.full.transitions);

  out += "### Layer A Sweep\n\n";
  out += std::format("- **Theta Grid**: min={}, max={}, rel_step={}, max_points={}, points={}\n\n",
                     fmt_float_g6(ca.sweep.theta_grid.min), fmt_float_g6(ca.sweep.theta_grid.max),
                     fmt_float_g6(ca.sweep.theta_grid.rel_step), ca.sweep.theta_grid.max_points,
                     ca.sweep.theta_grid.values.size());

  out += "#### Alpha Summary\n\n";
  out +=
      "| Alpha | Source | Round | Candidates | Records train | Records test | Pairs train | "
      "Pairs test | Best feasible train | Best feasible ratio train | Best unconstrained train | "
      "Theta* id | Theta* test | Theta* ratio test |\n";
  out += "|---|---|---|---|---|---|---|---|---|---|---|---|---|---|\n";
  for (const auto& a : ca.sweep.alphas) {
    std::string best_feas_train = "-";
    std::string best_feas_ratio_train = "-";
    for (const auto& c : a.kept) {
      if (c.feasible) {
        best_feas_train = fmt_float_g6(c.train.total);
        best_feas_ratio_train = fmt_float_opt(c.train.ratio_to_opt);
        break;
      }
    }
    const CandidateA* theta_star = nullptr;
    for (const auto& c : a.kept) {
      if (c.id == a.theta_star_id) {
        theta_star = &c;
        break;
      }
    }
    const std::string theta_star_id =
        theta_star != nullptr ? std::format("`{}`", theta_star->id) : "-";
    const std::string theta_star_test =
        theta_star != nullptr ? fmt_float_g6(theta_star->test.total) : "-";
    const std::string theta_star_ratio_test =
        theta_star != nullptr ? fmt_float_opt(theta_star->test.ratio_to_opt) : "-";
    out += std::format("| {} | {} | {} | {} | {} | {} | {} | {} | {} | {} | {} | {} | {} | {} |\n",
                       fmt_float_g6(a.alpha), a.source, a.round, a.n_candidates,
                       a.counts.records_train, a.counts.records_test, a.counts.pairs_train,
                       a.counts.pairs_test, best_feas_train, best_feas_ratio_train,
                       fmt_float_g6(a.best_unconstrained.train.total), theta_star_id,
                       theta_star_test, theta_star_ratio_test);
  }
  out.push_back('\n');

  out += "#### Out-of-Range Statistics by Alpha\n\n";
  out += "| Alpha | Records | Zero % | Below Min % | Above Max % |\n|---|---|---|---|---|\n";
  for (const auto& a : ca.sweep.alphas) {
    const std::int64_t rec = a.out_of_range.records;
    if (rec == 0) {
      out += std::format("| {} | 0 | - | - | - |\n", fmt_float_g6(a.alpha));
    } else {
      const auto denom = static_cast<double>(rec);
      const double z_pct = (static_cast<double>(a.out_of_range.zero) / denom) * 100.0;
      const double bm_pct = (static_cast<double>(a.out_of_range.below_min) / denom) * 100.0;
      const double am_pct = (static_cast<double>(a.out_of_range.above_max) / denom) * 100.0;
      out += std::format("| {} | {} | {}% | {}% | {}% |\n", fmt_float_g6(a.alpha), rec,
                         fmt_float_g6(z_pct), fmt_float_g6(bm_pct), fmt_float_g6(am_pct));
    }
  }
  out.push_back('\n');

  out += "#### Top-K Layer A Candidates\n\n";
  out +=
      "| ID | Alpha | Theta | Feasible Train | Train Total | Feasible Test | Test Total |\n"
      "|---|---|---|---|---|---|---|\n";
  for (const auto& c : ca.sweep.top_k) {
    out += std::format("| `{}` | {} | {} | {} | {} | {} | {} |\n", c.id, fmt_float_g6(c.alpha),
                       fmt_float_slice(c.theta), fmt_bool(c.feasible), fmt_float_g6(c.train.total),
                       fmt_bool(c.feasible_test), fmt_float_g6(c.test.total));
  }
  out.push_back('\n');

  out += "### Layer B Simulation\n\n";
  out +=
      "| ID | Alpha | Theta | Baseline | Chosen | Train Total | Train Ratio to OPT | "
      "Feasible Train | Feasible Test | Test Total | Test Ratio to OPT | Cold Ratio | "
      "Mean Latency (ms) |\n";
  out += "|---|---|---|---|---|---|---|---|---|---|---|---|---|\n";
  for (const auto& c : ca.full.candidates) {
    const bool is_chosen = ca.proposal.chosen_id.has_value() && *ca.proposal.chosen_id == c.id;
    out += std::format(
        "| `{}` | {} | {} | {} | {} | {} | {} | {} | {} | {} | {} | {} | {} |\n", c.id,
        fmt_float_g6(c.alpha), fmt_float_slice(c.theta), fmt_bool(c.is_baseline),
        fmt_bool(is_chosen), fmt_float_g6(c.train.total), fmt_float_opt(c.train.ratio_to_opt),
        fmt_bool(c.feasible), fmt_bool(c.feasible_test), fmt_float_g6(c.test.total),
        fmt_float_opt(c.test.ratio_to_opt), fmt_float_slice(c.train.cold_access_ratio),
        fmt_float_g6(c.train.mean_latency_ms));
  }
  out.push_back('\n');

  out += "#### Layer B vs Layer A\n\n";
  out +=
      "| ID | m | Transitions train | Transitions test | Eval jobs train | Eval jobs test | "
      "Delta total train | Delta total test | Layer A ratio train | Layer A ratio test |\n";
  out += "|---|---|---|---|---|---|---|---|---|---|\n";
  for (const auto& c : ca.full.candidates) {
    out += std::format("| `{}` | {} | {} | {} | {} | {} | {} | {} | {} | {} |\n", c.id,
                       c.min_object_size_bytes, sum_transitions(c.train.transitions),
                       sum_transitions(c.test.transitions), c.train.eval_jobs, c.test.eval_jobs,
                       fmt_float_g6(c.delta_total_train), fmt_float_g6(c.delta_total_test),
                       fmt_float_opt(c.layer_a.train.ratio_to_opt),
                       fmt_float_opt(c.layer_a.test.ratio_to_opt));
  }
  out.push_back('\n');

  if (ca.proposal.pareto.empty()) {
    out += "- **Pareto**: -\n\n";
  } else {
    out += "- **Pareto**: ";
    for (std::size_t i = 0; i < ca.proposal.pareto.size(); ++i) {
      if (i > 0) {
        out += ", ";
      }
      out += std::format("`{}`", ca.proposal.pareto[i]);
    }
    out += "\n\n";
  }

  out += "### Policy Proposal\n\n";
  out += std::format("- **Status**: `{}`\n", ca.proposal.status);
  if (ca.proposal.status == "FEASIBLE" && ca.proposal.chosen_id.has_value()) {
    out += std::format("- **Chosen Candidate ID**: `{}`\n", *ca.proposal.chosen_id);
  }
  out += std::format("- **Stability**: k={}, Spearman={}\n", ca.proposal.stability.k,
                     fmt_float_opt(ca.proposal.stability.spearman));
  if (ca.proposal.train_ties_with_chosen.has_value()) {
    out += std::format("- **Train Ties With Chosen**: {}\n", *ca.proposal.train_ties_with_chosen);
  } else {
    out += "- **Train Ties With Chosen**: -\n";
  }
  if (ca.proposal.chosen_gap.has_value()) {
    out += std::format("- **Chosen Gap**: Train Total={}, Test Total={}\n",
                       fmt_float_g6(ca.proposal.chosen_gap->train_total),
                       fmt_float_g6(ca.proposal.chosen_gap->test_total));
  } else {
    out += "- **Chosen Gap**: -\n";
  }

  if (ca.proposal.status == "FEASIBLE" && ca.proposal.chosen_id.has_value()) {
    out += "\n#### Proposed Policy (`proposed_policy.json`)\n\n```json\n";
    out += trim_right_crlf(ca.pol_bytes);
    out += "\n```\n\n";
  } else {
    out += "\nNo candidate satisfied objective constraints on the train window.\n\n";
    if (!ca.proposal.top_violators.empty()) {
      out +=
          "#### Top Violators\n\n| ID | Violation | Train Total | Mean Latency (ms) | "
          "Cold Ratio |\n|---|---|---|---|---|\n";
      for (const auto& tv : ca.proposal.top_violators) {
        out += std::format("| `{}` | {} | {} | {} | {} |\n", tv.id, fmt_float_g6(tv.violation),
                           fmt_float_g6(tv.train.total), fmt_float_g6(tv.train.mean_latency_ms),
                           fmt_float_slice(tv.train.cold_access_ratio));
      }
      out.push_back('\n');
    }
  }

  if (!ca.full.candidates.empty() && !ca.full.candidates[0].by_class.empty()) {
    out += "#### Class Breakdown\n\n";
    out +=
        "| Candidate | Class | Window | Total | Storage | Access | Move | Eval | Cold Ratio | "
        "Mean Latency (ms) |\n";
    out += "|---|---|---|---|---|---|---|---|---|---|\n";
    if (ca.proposal.chosen.has_value()) {
      render_cand_class_rows(out, "Chosen", *ca.proposal.chosen);
    }
    for (const auto& c : ca.full.candidates) {
      if (c.is_baseline) {
        render_cand_class_rows(out, "Baseline", c);
        break;
      }
    }
    out.push_back('\n');
  }
}

void render_simplifications(std::string& out) {
  out += "## 6. Simulator Simplifications and Limits\n\n";
  out += "### Simulator Simplifications\n\n";
  out +=
      "1. Transitions always succeed immediately; no STALE/BUSY/errors, no lease/PENDING.\n"
      "2. No cross-day counter ingestion: counters read at the start of `today` include only "
      "accesses up to `today − 1`.\n"
      "3. Every object is unversioned, current and has a real `id_tag`; `no_id_tag`, "
      "`null_noncurrent` and delete markers are not simulated.\n"
      "4. The trace is a matrix of daily access counts. Every object is created by a PUT on day 0 "
      "(counted in `y_0`), starts in the first tier of the policy and lives until the end of the "
      "trace; DELETE and re-creation are not simulated.\n"
      "5. Scheduler/queue delay, multiple workers, clock skew and the reconciler are not "
      "simulated.\n"
      "6. Request filtering (HEAD, LIST, failed requests) happens before the trace is built; every "
      "count is a successful data access.\n"
      "7. Every counted access is priced as a GET that reads the whole object (no byte ranges).\n"
      "8. All objects of a size category have the same size; each category is simulated "
      "independently on the same trace.\n\n";
  out += "### Lower Bound is not a Policy\n\n";
  out +=
      "OPT computes the dynamic programming lower bound over known futures (Viterbi offline "
      "optimal). It serves as a benchmark bound, not an online causal tiering policy.\n";
}

}  // namespace
}  // namespace report_detail

Result<std::string> generate_markdown_report(const std::filesystem::path& run_dir) {
  const auto loaded = report_detail::load_and_validate_run(run_dir);
  if (!loaded) {
    return std::unexpected(loaded.error());
  }
  std::string out;
  report_detail::render_metadata_and_payback(out, *loaded);
  report_detail::render_trace_summary(out, loaded->trace_summary);
  report_detail::render_category_overview_and_recency(out, *loaded);
  for (const auto& ca : loaded->categories) {
    report_detail::render_category_detail(out, ca);
  }
  report_detail::render_simplifications(out);
  return out;
}

}  // namespace tiering::algo
