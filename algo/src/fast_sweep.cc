// SPDX-License-Identifier: LGPL-2.1-or-later
#include "fast_sweep.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <format>
#include <functional>
#include <iterator>
#include <optional>
#include <set>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include "artifact_codec.h"
#include "fast_search.h"
#include "tiering/algo/aggregate.h"
#include "tiering/algo/artifact.h"
#include "tiering/algo/config.h"
#include "tiering/algo/cost.h"
#include "tiering/algo/fast.h"
#include "tiering/error.h"
#include "tiering/go_math.h"
#include "tiering/policy.h"

namespace tiering::algo::fast {
namespace detail {
Result<void> compare_metrics(std::string_view window, const WindowMetrics& table,
                             const WindowMetrics& exact) {
  auto check = [&](std::string_view name, double a, double b) -> Result<void> {
    double diff = std::abs(a - b);
    double scale = std::max(std::abs(a), std::abs(b));
    double error = scale > 0 ? diff / scale : diff;
    if (error > 1e-9) {
      return fail(
          ErrorKind::kInvalid,
          std::format("layer A table/evaluate mismatch: {} {} table={:.9f} eval={:.9f} {}={:.4e}",
                      window, name, a, b, scale > 0 ? "relErr" : "diff", error));
    }
    return {};
  };
  for (auto [name, field] : {std::pair{"total", &WindowMetrics::total},
                             {"storage", &WindowMetrics::storage},
                             {"access", &WindowMetrics::access},
                             {"move", &WindowMetrics::move},
                             {"latency", &WindowMetrics::mean_latency_ms}}) {
    if (auto ok = check(name, table.*field, exact.*field); !ok) {
      return ok;
    }
  }
  for (std::size_t j = 0;
       j < std::min(table.cold_access_ratio.size(), exact.cold_access_ratio.size()); ++j) {
    if (auto ok = check(std::format("cold_ratio[{}]", j), table.cold_access_ratio[j],
                        exact.cold_access_ratio[j]);
        !ok) {
      return ok;
    }
  }
  return {};
}

Result<std::vector<AlphaArtifact>> run_round(
    std::span<const double> alphas, std::size_t workers,
    const std::function<Result<AlphaArtifact>(double)>& run) {
  // Claim sorted jobs in order. On failure all earlier jobs are already claimed;
  // let them finish so the first error is deterministic.
  std::vector<Result<AlphaArtifact>> slots(alphas.size());
  std::vector<std::exception_ptr> exceptions(alphas.size());
  std::atomic<std::size_t> next{0};
  std::stop_source stop;
  auto work = [&](const std::stop_token& token) {
    while (!token.stop_requested()) {
      auto i = next.fetch_add(1);
      if (i >= alphas.size()) {
        return;
      }
      try {
        slots[i] = run(alphas[i]);
      } catch (...) {
        // Defer error formatting until all workers have released their tables.
        exceptions[i] = std::current_exception();
      }
      if (exceptions[i] || !slots[i]) {
        stop.request_stop();
        return;
      }
    }
  };
  std::vector<std::jthread> threads;
  try {
    workers = std::max<std::size_t>(workers, 1);
    for (std::size_t i = 0; i < std::min(workers, alphas.size()); ++i) {
      threads.emplace_back(work, stop.get_token());
    }
  } catch (...) {
    stop.request_stop();
    return fail(ErrorKind::kTransient, "cannot start sweep workers");
  }
  for (auto& thread : threads) {
    thread.join();
  }
  std::vector<AlphaArtifact> result;
  result.reserve(slots.size());
  for (std::size_t i = 0; i < slots.size(); ++i) {
    if (exceptions[i]) {
      auto message = "sweep worker (alpha=" + artifact_detail::go_format_float_g(alphas[i]) + "): ";
      try {
        std::rethrow_exception(exceptions[i]);
      } catch (const std::exception& e) {
        return fail(ErrorKind::kTransient, message + e.what());
      } catch (...) {
        return fail(ErrorKind::kTransient, message + "unknown exception");
      }
    }
    auto& slot = slots[i];
    if (!slot) {
      return std::unexpected(slot.error());
    }
    result.push_back(std::move(*slot));
  }
  return result;
}
}  // namespace detail

namespace {
bool rank_candidate(const CandidateA& a, const CandidateA& b) { return better(a, b); }

struct Search {
  const Dataset& data;
  const CostModel& model;
  std::span<const std::string> tiers;
  std::size_t initial;
  Windows windows;
  std::span<const double> grid;
  const Experiment& exp;
  const OPTData* opt;
  const ResolvedObjective& objective;
  std::span<const std::size_t> base;
  std::int64_t minimum;

  Result<void> verify(CandidateA& candidate) const {
    auto exact =
        evaluate(data, model, tiers, initial, candidate.alpha, candidate.theta, minimum, windows);
    if (!exact) {
      return fail(exact.error().kind,
                  "evaluate candidate " + candidate.id + ": " + exact.error().message);
    }
    if (auto ok = detail::compare_metrics("train", candidate.train, exact->train); !ok) {
      return ok;
    }
    if (auto ok = detail::compare_metrics("test", candidate.test, exact->test); !ok) {
      return ok;
    }
    candidate.train = std::move(exact->train);
    candidate.test = std::move(exact->test);
    if (opt && opt->train.total > 0) {
      candidate.train.ratio_to_opt = candidate.train.total / opt->train.total;
    }
    if (opt && opt->test.total > 0) {
      candidate.test.ratio_to_opt = candidate.test.total / opt->test.total;
    }
    return {};
  }

  Result<AlphaArtifact> search(double alpha, std::int64_t round) const {
    const auto label = artifact_detail::go_format_float_g(alpha);
    auto tables = build_alpha_tables(data, model, tiers, initial, alpha, grid, minimum, windows,
                                     exp.max_records);
    if (!tables) {
      return fail(tables.error().kind,
                  "build tables (alpha=" + label + "): " + tables.error().message);
    }
    AlphaArtifact out;
    out.alpha = alpha;
    out.round = round;
    out.source = round ? "refine" : "coarse";
    out.counts = {tables->train.counts.back(), tables->test.counts.back(), tables->train.n_pairs,
                  tables->test.n_pairs};
    // Keep only the requested winners, even for a quadratic three-tier grid.
    auto& kept = out.kept;
    auto consider = [&](CandidateA candidate) {
      const auto& best = out.best_unconstrained;
      if (out.n_candidates++ == 0 || std::tie(candidate.train.total, candidate.theta) <
                                         std::tie(best.train.total, best.theta)) {
        out.best_unconstrained = candidate;
      }
      if (std::cmp_greater_equal(kept.size(), exp.k_per_alpha)) {
        if (!better(candidate, kept.front())) {
          return;
        }
        std::pop_heap(kept.begin(), kept.end(), rank_candidate);
        kept.pop_back();
      }
      kept.push_back(std::move(candidate));
      std::push_heap(kept.begin(), kept.end(), rank_candidate);
    };
    if (tiers.size() >= 4) {
      auto cd = coordinate_descent(*tables, exp.cd, base, objective);
      if (!cd) {
        return fail(cd.error().kind, "CD (alpha=" + label + "): " + cd.error().message);
      }
      out.cd = cd->stats;
      for (auto& c : cd->candidates) {
        consider(std::move(c));
      }
    } else {
      auto visit = [&](std::span<const std::size_t> indices) {
        auto c = detail::score_train(*tables, objective, tables->train.evaluate_window(indices));
        // Enumeration is lexicographic, so a tie cannot displace an earlier point.
        if (std::cmp_greater_equal(kept.size(), exp.k_per_alpha) &&
            c.train.total >= out.best_unconstrained.train.total && !better(c, kept.front())) {
          ++out.n_candidates;
          return;
        }
        detail::complete_candidate(c, *tables, indices, objective);
        consider(std::move(c));
      };
      for (std::size_t i = 0; i < grid.size(); ++i) {
        if (tiers.size() == 2) {
          visit(std::array{i});
        } else {
          for (std::size_t j = 0; j < i; ++j) {
            visit(std::array{i, j});
          }
        }
      }
    }
    if (kept.empty()) {
      return fail(ErrorKind::kInvalid, "no candidates generated for alpha=" + label);
    }
    std::sort_heap(kept.begin(), kept.end(), rank_candidate);
    for (auto& c : kept) {
      if (auto ok = verify(c); !ok) {
        return std::unexpected(ok.error());
      }
    }
    if (auto ok = verify(out.best_unconstrained); !ok) {
      return std::unexpected(ok.error());
    }
    auto stats =
        count_out_of_range(data, alpha, exp.theta_grid.min, exp.theta_grid.max, minimum, windows);
    if (!stats) {
      return std::unexpected(stats.error());
    }
    out.out_of_range = *stats;
    out.theta_star_id = kept.front().id;
    return out;
  }
};

std::vector<double> refine(const std::vector<AlphaArtifact>& tested, const Experiment& exp) {
  std::vector<std::size_t> rank;
  std::set<double> seen;
  for (std::size_t i = 0; i < tested.size(); ++i) {
    rank.push_back(i);
    seen.insert(tested[i].alpha);
  }
  std::sort(rank.begin(), rank.end(),
            [&](auto a, auto b) { return better(tested[a].kept.front(), tested[b].kept.front()); });
  std::vector<double> points;
  auto between = [&](double star, double neighbor) {
    for (std::int64_t i = 0; i < exp.refine_points; ++i) {
      double p = static_cast<double>(i + 1) / (static_cast<double>(exp.refine_points) + 1);
      double a = star * go_pow(neighbor / star, p);
      if (!(a > 0 && a < 1)) {
        continue;
      }
      auto close = [&](double other) { return std::abs(a - other) <= 1e-9 * std::max(a, other); };
      auto it = seen.lower_bound(a);
      if ((it != seen.end() && close(*it)) || (it != seen.begin() && close(*std::prev(it)))) {
        continue;
      }
      seen.insert(it, a);
      points.push_back(a);
    }
  };
  for (std::size_t i = 0; i < rank.size() && std::cmp_less(i, exp.refine_top); ++i) {
    auto j = rank[i];
    if (j) {
      between(tested[j].alpha, tested[j - 1].alpha);
    }
    if (j + 1 < tested.size()) {
      between(tested[j].alpha, tested[j + 1].alpha);
    }
  }
  std::sort(points.begin(), points.end());
  return points;
}
}  // namespace

Result<SweepData> sweep(const Dataset& data, const CostModel& model, const Policy& policy,
                        std::size_t initial, Windows windows, std::span<const double> grid,
                        const Experiment& exp, const OPTData* opt) {
  auto objective = resolve_objective(exp, policy);
  if (!objective) {
    return fail(objective.error().kind, "resolve objective: " + objective.error().message);
  }
  if (policy.tiers.size() < 2 || initial >= policy.tiers.size() || grid.empty() ||
      exp.k_per_alpha < 1 || exp.top_k < 0 || exp.workers > kMaxWorkers) {
    return fail(ErrorKind::kInvalid, "invalid sweep parameters");
  }
  // Equal-cost pruning depends on visiting threshold vectors in lexicographic order.
  for (std::size_t i = 0; i < grid.size(); ++i) {
    if (!std::isfinite(grid[i]) || (i && !(grid[i] > grid[i - 1]))) {
      return fail(ErrorKind::kInvalid, "theta grid must be finite and strictly increasing");
    }
  }
  if (policy.tiers.size() == 3 && grid.size() > 2048) {
    return fail(ErrorKind::kInvalid, "theta grid exceeds three-tier limit");
  }
  SweepData result;
  result.schema = kSchemaSweepV2;
  result.windows = {windows.train_start, windows.split, windows.end};
  const auto& cfg = exp.theta_grid;
  result.theta_grid = {cfg.min,        cfg.max,      cfg.rel_step,
                       cfg.max_points, std::nullopt, {grid.begin(), grid.end()}};
  if (!cfg.extra.empty() || cfg.explicit_empty_extra) {
    result.theta_grid.extra = cfg.extra;
  }
  std::vector<std::size_t> base;
  for (const auto& tier : policy.tiers) {
    result.tiers.push_back(tier.storage_class);
    if (result.tiers.size() < policy.tiers.size()) {
      auto it = std::lower_bound(grid.begin(), grid.end(), tier.min_score);
      base.push_back(std::min(static_cast<std::size_t>(it - grid.begin()), grid.size() - 1));
    }
  }
  result.initial_tier = result.tiers[initial];
  // Only the full simulation baseline uses the policy's minimum size.
  Search search{data, model, result.tiers, initial, windows, grid, exp, opt, *objective, base, 0};
  std::set<double> coarse;
  for (double a : exp.alpha_grid) {
    if (a > 0 && a < 1) {
      coarse.insert(a);
    }
  }
  std::vector<double> jobs(coarse.begin(), coarse.end());
  auto& all = result.alphas;
  for (std::int64_t round = 0; !jobs.empty(); ++round) {
    auto batch =
        detail::run_round(jobs, static_cast<std::size_t>(std::max<std::int64_t>(1, exp.workers)),
                          [&](double a) { return search.search(a, round); });
    if (!batch) {
      return std::unexpected(batch.error());
    }
    auto old = all.size();
    all.insert(all.end(), std::make_move_iterator(batch->begin()),
               std::make_move_iterator(batch->end()));
    std::inplace_merge(all.begin(), all.begin() + static_cast<std::ptrdiff_t>(old), all.end(),
                       [](const auto& a, const auto& b) { return a.alpha < b.alpha; });
    if (round >= exp.refine_rounds) {
      break;
    }
    jobs = refine(all, exp);
  }
  // Distinct alphas and distinct threshold vectors guarantee unique IDs.
  for (const auto& art : all) {
    result.top_k.insert(result.top_k.end(), art.kept.begin(), art.kept.end());
  }
  std::sort(result.top_k.begin(), result.top_k.end(), rank_candidate);
  if (std::cmp_greater(result.top_k.size(), exp.top_k)) {
    result.top_k.resize(static_cast<std::size_t>(exp.top_k));
  }
  return result;
}
}  // namespace tiering::algo::fast
