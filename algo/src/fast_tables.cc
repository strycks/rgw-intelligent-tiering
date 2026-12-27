// SPDX-License-Identifier: LGPL-2.1-or-later
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <format>
#include <limits>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "artifact_codec.h"
#include "fast_days.h"
#include "tiering/algo/aggregate.h"
#include "tiering/algo/artifact.h"
#include "tiering/algo/config.h"
#include "tiering/algo/cost.h"
#include "tiering/algo/fast.h"
#include "tiering/error.h"

namespace tiering::algo::fast {

namespace {

Result<void> check_limit(const Dataset& data, double alpha, std::int64_t minimum, Windows windows,
                         std::int64_t limit) {
  if (limit <= 0) {
    return {};
  }
  // Budget both a record and a possible transition, even when buckets later coincide.
  std::uint64_t days = 0;
  for (const auto& obj : data.objects) {
    const auto end = std::min(obj.end_day, windows.end);
    if (obj.size < minimum || obj.create_day >= end) {
      continue;
    }
    const auto start = std::max(obj.create_day + 1, windows.train_start);
    if (start >= end) {
      continue;
    }
    const auto length = static_cast<std::uint64_t>(end) - static_cast<std::uint64_t>(start);
    if (length > std::numeric_limits<std::uint64_t>::max() / 2 - days) {
      return fail(ErrorKind::kInvalid, "record count overflow");
    }

    days += length;
  }

  if (days * 2 > static_cast<std::uint64_t>(limit)) {
    return fail(ErrorKind::kInvalid,
                std::format("max_records exceeded (alpha={}): count {} > limit {}",
                            artifact_detail::go_format_float_g(alpha), days * 2, limit));
  }

  return {};
}

struct CostSum {
  Neumaier storage, access, latency;

  void add(Costs costs) {
    storage.add(costs.storage);
    access.add(costs.access);
    latency.add(costs.latency);
  }

  Costs value() const { return {storage.value(), access.value(), latency.value()}; }
};

class Builder {
 public:
  Builder(std::span<const std::string> tiers, std::size_t initial, std::span<const double> grid)
      : grid_(grid), width_(grid.size() + 1), costs_(tiers.size() * width_), reads_(width_) {
    table_.tiers.assign(tiers.begin(), tiers.end());
    table_.initial = initial;
    table_.constant_cold.resize(tiers.size());
    table_.counts.resize(width_ + 1);
    if (tiers.size() == 2) {
      table_.moves.resize(width_);
    }
    if (tiers.size() == 3) {
      table_.moves.resize(width_ * width_);
    }
  }

  void add(detail::Day day) {
    auto cost = [&](std::size_t tier) {
      return Costs{day.prices.storage[tier], day.prices.access_cost(tier, day.count),
                   static_cast<double>(day.count) * day.latency[tier]};
    };
    if (day.constant) {
      auto value = cost(table_.initial);
      table_.constant.storage += value.storage;
      table_.constant.access += value.access;
      table_.constant.latency += value.latency;
      table_.constant_reads += day.count;
      for (std::size_t j = 1; j <= table_.initial; ++j) {
        table_.constant_cold[j] += day.count;
      }
      return;
    }

    auto bucket = bucket_of(day.current, grid_);
    for (std::size_t j = 0; j < table_.tiers.size(); ++j) {
      costs_[j * width_ + bucket].add(cost(j));
    }

    reads_[bucket].add(day.count);
    ++table_.counts[bucket + 1];
    auto previous = day.initial ? table_.initial : bucket_of(day.previous, grid_);
    if (day.initial || previous != bucket) {
      add_pair({previous, bucket, day.initial, 0}, day);
    }
  }

  AlphaWindowTable finish() {
    table_.prefix.resize(table_.tiers.size() * (width_ + 1));
    for (std::size_t j = 0; j < table_.tiers.size(); ++j) {
      CostSum sum;
      for (std::size_t b = 0; b < width_; ++b) {
        sum.add(costs_[j * width_ + b].value());
        table_.prefix[j * (width_ + 1) + b + 1] = sum.value();
      }
    }

    Neumaier reads;
    table_.reads.resize(width_ + 1);
    for (std::size_t b = 0; b < width_; ++b) {
      reads.add(reads_[b].value());
      table_.reads[b + 1] = reads.value();
      table_.counts[b + 1] += table_.counts[b];
    }

    if (!table_.pairs.empty()) {
      return std::move(table_);
    }
    // Integrate vertically before horizontally to preserve rounding.
    auto& moves = table_.moves;
    for (std::size_t i = width_; i < moves.size(); ++i) {
      moves[i] += moves[i - width_];
    }
    for (std::size_t row = 0; row < moves.size(); row += width_) {
      for (std::size_t j = 1; j < width_; ++j) {
        moves[row + j] += moves[row + j - 1];
      }
    }

    return std::move(table_);
  }

 private:
  void add_pair(TransitionPair pair, const detail::Day& day) {
    ++table_.n_pairs;
    const auto& tiers = table_.tiers;
    auto& moves = table_.moves;
    const auto g = grid_.size();
    if (tiers.size() == 2) {
      // An initial tier behaves like a bucket above or below every threshold.
      auto prev = pair.initial ? (table_.initial == 0 ? g : 0) : pair.previous;
      auto from = pair.initial ? table_.initial : static_cast<std::size_t>(prev < pair.current);
      double delta = day.prices.move_cost(from, 1 - from);
      moves[std::min(prev, pair.current)] += delta;
      moves[std::max(prev, pair.current)] -= delta;
    } else if (tiers.size() == 3) {
      // The tier pair is constant between consecutive bucket cuts on either axis.
      auto prev = pair.initial ? pair.current : pair.previous;
      std::array cuts{std::size_t{0}, std::min(prev, pair.current), std::max(prev, pair.current),
                      g};
      for (std::size_t r = 0; r < 3; ++r) {
        for (std::size_t c = 0; c < 3; ++c) {
          auto top = cuts[r], bottom = cuts[r + 1], left = cuts[c], right = cuts[c + 1];
          if (top == bottom || left == right) {
            continue;
          }
          std::array indices{top, left};
          auto from = pair.initial ? table_.initial : tier_of_bucket(prev, indices);
          auto to = tier_of_bucket(pair.current, indices);
          if (from == to) {
            continue;
          }
          double delta = day.prices.move_cost(from, to);
          if (delta == 0) {
            continue;
          }
          moves[top * width_ + left] += delta;
          moves[bottom * width_ + left] -= delta;
          moves[top * width_ + right] -= delta;
          moves[bottom * width_ + right] += delta;
        }
      }
    } else {
      const auto [it, inserted] = offsets_.try_emplace(day.size, moves.size());
      if (inserted) {
        moves.insert(moves.end(), day.prices.move.begin(), day.prices.move.end());
      }
      pair.price_offset = it->second;
      table_.pairs.push_back(pair);
    }
  }

  std::unordered_map<std::int64_t, std::size_t> offsets_;
  std::span<const double> grid_;
  std::size_t width_;
  std::vector<CostSum> costs_;
  std::vector<Neumaier> reads_;
  AlphaWindowTable table_;
};
}  // namespace

Result<AlphaTables> build_alpha_tables(const Dataset& data, const CostModel& model,
                                       std::span<const std::string> tiers, std::size_t initial,
                                       double alpha, std::span<const double> grid,
                                       std::int64_t minimum, Windows windows,
                                       std::int64_t max_records) {
  if (auto ok = check_limit(data, alpha, minimum, windows, max_records); !ok) {
    return std::unexpected(ok.error());
  }
  if (initial >= tiers.size()) {
    return fail(ErrorKind::kInvalid, "invalid initial tier");
  }
  if (grid.size() > std::vector<double>().max_size() - 2) {
    return fail(ErrorKind::kInvalid, "table size overflow");
  }
  const auto width = grid.size() + 1;
  if (width > std::vector<CostSum>().max_size() / tiers.size() ||
      width + 1 > std::vector<Costs>().max_size() / tiers.size() ||
      (tiers.size() == 3 && width > std::vector<double>().max_size() / width)) {
    return fail(ErrorKind::kInvalid, "table size overflow");
  }

  Builder train(tiers, initial, grid), test(tiers, initial, grid);
  if (auto ok = detail::accumulate_days(data, model, tiers, alpha, minimum, windows, "ewma update",
                                        train, test);
      !ok) {
    return std::unexpected(ok.error());
  }
  return AlphaTables{train.finish(), test.finish(), alpha, minimum, {grid.begin(), grid.end()}};
}

WindowMetrics AlphaWindowTable::evaluate_window(std::span<const std::size_t> indices) const {
  const auto width = counts.size() - 1;
  auto costs = constant;
  WindowMetrics result;
  result.cold_access_ratio.resize(tiers.size() - 1);
  auto& fractions = result.tier_fraction.emplace(tiers.size());
  const double total_reads = reads.back() + constant_reads;
  for (std::size_t j = 0; j < tiers.size(); ++j) {
    const auto hi = j == 0 ? width : indices[j - 1] + 1;
    const auto lo = j + 1 == tiers.size() ? 0 : indices[j] + 1;
    if (hi > lo) {
      const auto offset = j * (width + 1);
      const auto& upper = prefix[offset + hi];
      const auto& lower = prefix[offset + lo];
      costs.storage += upper.storage - lower.storage;
      costs.access += upper.access - lower.access;
      costs.latency += upper.latency - lower.latency;
      if (counts.back() > 0) {
        fractions[j] =
            static_cast<double>(counts[hi] - counts[lo]) / static_cast<double>(counts.back());
      }
    }

    if (j > 0 && total_reads > 0) {
      result.cold_access_ratio[j - 1] = (reads[hi] + constant_cold[j]) / total_reads;
    }
  }

  if (total_reads > 0) {
    result.mean_latency_ms = costs.latency / total_reads;
  }
  if (tiers.size() == 2) {
    result.move = moves[indices[0]];
  } else if (tiers.size() == 3) {
    result.move = moves[indices[0] * width + indices[1]];
  } else {
    for (const auto& pair : pairs) {
      auto from = pair.initial ? initial : tier_of_bucket(pair.previous, indices);
      auto to = tier_of_bucket(pair.current, indices);
      if (from != to) {
        result.move += moves[pair.price_offset + from * tiers.size() + to];
      }
    }
  }

  result.storage = costs.storage;
  result.access = costs.access;
  result.total = costs.storage + costs.access + result.move;
  return result;
}

}  // namespace tiering::algo::fast
