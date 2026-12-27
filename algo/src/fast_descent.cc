// SPDX-License-Identifier: LGPL-2.1-or-later
#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <format>
#include <functional>
#include <numeric>
#include <random>
#include <set>
#include <span>
#include <tuple>
#include <utility>
#include <vector>

#include "fast_search.h"
#include "tiering/algo/artifact.h"
#include "tiering/algo/config.h"
#include "tiering/algo/fast.h"
#include "tiering/error.h"

namespace tiering::algo::fast {
namespace {
void add_range(Costs& costs, const AlphaWindowTable& table, std::size_t tier, std::size_t lo,
               std::size_t hi) {
  const auto row = tier * table.reads.size();
  const auto& lower = table.prefix[row + lo];
  const auto& upper = table.prefix[row + hi];
  costs.storage += upper.storage - lower.storage;
  costs.access += upper.access - lower.access;
  costs.latency += upper.latency - lower.latency;
}

}  // namespace

namespace detail {
CandidateA score_train(const AlphaTables& tables, const ResolvedObjective& objective,
                       WindowMetrics train) {
  CandidateA candidate;
  candidate.alpha = tables.alpha;
  candidate.min_object_size_bytes = tables.minimum;
  std::tie(candidate.feasible, candidate.violation) = check_feasibility(objective, train);
  candidate.train = std::move(train);
  return candidate;
}

void complete_candidate(CandidateA& candidate, const AlphaTables& tables,
                        std::span<const std::size_t> indices, const ResolvedObjective& objective) {
  candidate.theta.reserve(indices.size());
  for (auto i : indices) {
    candidate.theta.push_back(tables.grid[i]);
  }
  candidate.id =
      format_candidate_id(candidate.alpha, candidate.theta, candidate.min_object_size_bytes);
  candidate.test = tables.test.evaluate_window(indices);
  candidate.feasible_test = check_feasibility(objective, candidate.test).first;
}

TrainSlice::TrainSlice(const AlphaWindowTable& table, std::span<const std::size_t> indices,
                       std::size_t coordinate)
    : table_(table),
      p_(coordinate),
      lo_(p_ + 1 < indices.size() ? indices[p_ + 1] + 1 : 0),
      end_(p_ ? indices[p_ - 1] : table.reads.size() - 2),
      fixed_(table.constant),
      moves_(end_ - lo_ + 1),
      cold_(indices.size()) {
  const auto n = table.tiers.size();
  std::vector<std::size_t> k(indices.begin(), indices.end());
  // A transition's price changes only when the threshold crosses either bucket.
  // Accumulate each constant interval in pair order to preserve rounding.
  for (const auto& pair : table.pairs) {
    const auto prev = pair.initial ? pair.current : pair.previous;
    std::array cuts{lo_, std::clamp(std::min(prev, pair.current), lo_, end_),
                    std::clamp(std::max(prev, pair.current), lo_, end_), end_};
    for (std::size_t i = 1; i < cuts.size(); ++i) {
      if (cuts[i - 1] == cuts[i]) {
        continue;
      }
      k[p_] = cuts[i - 1];
      auto from = pair.initial ? table.initial : tier_of_bucket(pair.previous, k);
      auto to = tier_of_bucket(pair.current, k);
      if (from != to) {
        double price = table.moves[pair.price_offset + from * n + to];
        moves_[cuts[i - 1] - lo_] += price;
        moves_[cuts[i] - lo_] -= price;
      }
    }
  }
  std::partial_sum(moves_.begin(), moves_.end(), moves_.begin());
  for (std::size_t j = 0; j < n; ++j) {
    auto hi = j ? indices[j - 1] + 1 : table.reads.size() - 1;
    auto lo = j < indices.size() ? indices[j] + 1 : 0;
    if (j != p_ && j != p_ + 1) {
      add_range(fixed_, table, j, lo, hi);
    }
    if (j) {
      cold_[j - 1] = table.reads[hi] + table.constant_cold[j];
    }
  }
}

WindowMetrics TrainSlice::evaluate(std::size_t x) const {
  auto costs = fixed_;
  add_range(costs, table_, p_, x + 1, end_ + 1);
  add_range(costs, table_, p_ + 1, lo_, x + 1);
  WindowMetrics metrics;
  metrics.storage = costs.storage;
  metrics.access = costs.access;
  metrics.move = moves_[x - lo_];
  metrics.total = metrics.storage + metrics.access + metrics.move;
  metrics.cold_access_ratio = cold_;
  const double reads = table_.reads.back() + table_.constant_reads;
  if (reads > 0) {
    metrics.mean_latency_ms = costs.latency / reads;
    metrics.cold_access_ratio[p_] = table_.reads[x + 1] + table_.constant_cold[p_ + 1];
    for (auto& ratio : metrics.cold_access_ratio) {
      ratio /= reads;
    }
  }
  return metrics;
}
}  // namespace detail

Result<DescentResult> coordinate_descent(const AlphaTables& tables, CDConfig config,
                                         std::span<const std::size_t> base,
                                         const ResolvedObjective& objective) {
  const auto g = tables.grid.size();
  const auto count = tables.train.tiers.size() - 1;
  if (g < count) {
    return fail(ErrorKind::kInvalid,
                std::format("coordinate descent requires grid size G >= T-1 ({} < {})", g, count));
  }
  if (count == 0 || base.size() != count || base.front() >= g ||
      std::adjacent_find(base.begin(), base.end(), std::less<>()) != base.end()) {
    return fail(ErrorKind::kInvalid, "invalid base threshold indices");
  }
  const auto alpha_bits = std::bit_cast<std::uint64_t>(tables.alpha);
  std::seed_seq seq{
      static_cast<std::uint32_t>(config.seed),
      static_cast<std::uint32_t>(config.seed >> 32),
      static_cast<std::uint32_t>(alpha_bits),
      static_cast<std::uint32_t>(alpha_bits >> 32),
  };
  std::mt19937_64 rng(seq);
  std::vector<std::size_t> perm(g);
  DescentResult result;
  auto& stats = result.stats;
  std::set<std::vector<std::size_t>> seen;
  std::vector<std::size_t> k(base.begin(), base.end());
  for (std::int64_t r = 0; r < config.restarts; ++r) {
    if (r) {
      std::iota(perm.begin(), perm.end(), std::size_t{0});
      std::shuffle(perm.begin(), perm.end(), rng);
      for (std::size_t i = 0; i < count; ++i) {
        k[i] = perm[i];
      }
      std::sort(k.begin(), k.end(), std::greater<>());
    }
    auto best = detail::score_train(tables, objective, tables.train.evaluate_window(k));
    for (std::int64_t round = 0; round < config.max_rounds; ++round) {
      bool changed = false;
      for (std::size_t p = 0; p < count; ++p) {
        // Clamping a custom grid can collapse adjacent base thresholds.
        const auto lo = p + 1 < count ? k[p + 1] + 1 : 0;
        const auto end = p ? k[p - 1] : g;
        if (lo >= end) {
          continue;
        }
        detail::TrainSlice slice(tables.train, k, p);
        ++stats.slice_builds;
        stats.pair_visits += static_cast<std::int64_t>(tables.train.pairs.size());
        const auto old = k[p];
        auto selected = old;
        for (auto x = slice.begin_index(); x < slice.end_index(); ++x) {
          // All other thresholds are fixed, so x alone breaks a training tie.
          auto candidate = detail::score_train(tables, objective, slice.evaluate(x));
          if (better(candidate, best) || (x < selected && !better(best, candidate))) {
            best = std::move(candidate);
            selected = x;
          }
        }
        k[p] = selected;
        changed = changed || selected != old;
      }
      if (!changed) {
        break;
      }
    }
    if (seen.insert(k).second) {
      ++stats.test_evals;
      auto candidate = detail::score_train(tables, objective, tables.train.evaluate_window(k));
      detail::complete_candidate(candidate, tables, k, objective);
      result.candidates.push_back(std::move(candidate));
    }
  }
  if (result.candidates.empty()) {
    return fail(ErrorKind::kInvalid, "no candidates found in coordinate descent");
  }
  return result;
}
}  // namespace tiering::algo::fast
