// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/algo/recency.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <format>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "object_prices.h"
#include "tiering/algo/aggregate.h"
#include "tiering/algo/artifact.h"
#include "tiering/algo/config.h"
#include "tiering/algo/cost.h"
#include "tiering/error.h"

namespace tiering::algo {
namespace {

struct AccWindow {
  double storage = 0.0;
  double access = 0.0;
  double move = 0.0;
  std::int64_t y = 0;
  double lat = 0.0;
  std::vector<std::int64_t> cold;
  std::map<std::string, std::int64_t> trans;

  explicit AccWindow(std::size_t n_tiers) : cold(n_tiers, 0) {}

  WindowMetrics finish(std::size_t n_tiers) const {
    const double total = (storage + access) + move;
    std::vector<double> cold_ratio(n_tiers - 1, 0.0);
    double mean_lat = 0.0;
    if (y > 0) {
      const auto y_f = static_cast<double>(y);
      mean_lat = lat / y_f;
      for (std::size_t j = 1; j < n_tiers; ++j) {
        cold_ratio[j - 1] = static_cast<double>(cold[j]) / y_f;
      }
    }
    return WindowMetrics{
        .total = total,
        .storage = storage,
        .access = access,
        .move = move,
        .eval = 0.0,
        .cold_access_ratio = std::move(cold_ratio),
        .mean_latency_ms = mean_lat,
        .transitions = trans,
        .eval_jobs = 0,
        .tier_fraction = std::nullopt,
        .ratio_to_opt = std::nullopt,
    };
  }
};

struct ClassWindows {
  AccWindow train;
  AccWindow test;

  explicit ClassWindows(std::size_t n_tiers) : train(n_tiers), test(n_tiers) {}
};

}  // namespace

Result<void> validate_recency_config(const RecencyConfig& cfg, int n_tiers) {
  if (n_tiers < 2) {
    return fail(ErrorKind::kInvalid, std::format("number of tiers must be >= 2, got {}", n_tiers));
  }
  const auto expected_len = static_cast<std::size_t>(n_tiers - 1);
  if (cfg.idle_days.size() != expected_len) {
    return fail(ErrorKind::kInvalid, std::format("idle_days length {} != nTiers-1 ({})",
                                                 cfg.idle_days.size(), expected_len));
  }
  if (cfg.min_object_size_bytes < 0) {
    return fail(ErrorKind::kInvalid, std::format("min_object_size_bytes cannot be negative ({})",
                                                 cfg.min_object_size_bytes));
  }
  for (std::size_t i = 0; i < cfg.idle_days.size(); ++i) {
    const std::int64_t d = cfg.idle_days[i];
    if (d < 2 || d > 36500) {
      return fail(ErrorKind::kInvalid,
                  std::format("idle_days[{}] = {} out of valid range [2, 36500]", i, d));
    }
    if (i > 0 && d <= cfg.idle_days[i - 1]) {
      return fail(ErrorKind::kInvalid,
                  std::format("idle_days not strictly increasing at index {}: {} <= {}", i, d,
                              cfg.idle_days[i - 1]));
    }
  }
  return {};
}

int recency_desired_tier(std::int64_t idle, std::span<const std::int64_t> idle_days) noexcept {
  int want = 0;
  for (const std::int64_t d : idle_days) {
    if (idle >= d) {
      ++want;
    }
  }
  return want;
}

Result<RecencyResult> run_recency(const Dataset& ds, const CostModel& cm,
                                  std::span<const std::string> tiers, int initial_tier_idx,
                                  const RecencyConfig& cfg, const Windows& windows) {
  const std::size_t n_tiers = tiers.size();
  if (auto ok = validate_recency_config(cfg, static_cast<int>(n_tiers)); !ok) {
    return fail(ErrorKind::kInvalid, std::format("invalid config: {}", ok.error().message));
  }
  if (initial_tier_idx < 0 || static_cast<std::size_t>(initial_tier_idx) >= n_tiers) {
    const std::string msg =
        std::format("initial tier index {} out of bounds [0, {})", initial_tier_idx, n_tiers);
    return fail(ErrorKind::kInvalid, msg);
  }

  std::vector<double> latency_ms(n_tiers, 0.0);
  for (std::size_t t = 0; t < n_tiers; ++t) {
    const auto it = cm.tiers.find(tiers[t]);
    if (it == cm.tiers.end()) {
      return fail(ErrorKind::kInvalid,
                  std::format("tier \"{}\" not found in cost model", tiers[t]));
    }
    latency_ms[t] = static_cast<double>(it->second.latency_ms);
  }

  std::vector<std::string> pair_names(n_tiers * n_tiers);
  for (std::size_t from_t = 0; from_t < n_tiers; ++from_t) {
    for (std::size_t to_t = 0; to_t < n_tiers; ++to_t) {
      if (from_t != to_t) {
        pair_names[from_t * n_tiers + to_t] = tiers[from_t] + "->" + tiers[to_t];
      }
    }
  }

  AccWindow agg_train(n_tiers);
  AccWindow agg_test(n_tiers);
  std::map<std::string, ClassWindows> by_class_acc;
  std::map<std::string, std::int64_t> total_transitions;
  std::vector<std::int64_t> final_counts(n_tiers, 0);
  std::int64_t living_count = 0;

  for (const auto& obj : ds.objects) {
    const std::string cls = obj.label_class.empty() ? "unlabeled" : obj.label_class;
    auto [cw_it, inserted] = by_class_acc.try_emplace(cls, n_tiers);
    (void)inserted;
    ClassWindows& cw = cw_it->second;

    const ObjectPrices prices = build_object_prices(cm, tiers, obj.size);
    const std::int64_t c = obj.create_day;
    const std::int64_t limit = std::min(obj.end_day, windows.end);

    auto cur = static_cast<std::size_t>(initial_tier_idx);
    std::int64_t last = c;
    std::size_t acc_idx = 0;

    for (std::int64_t d = c; d < limit; ++d) {
      const bool is_train = d >= windows.train_start && d < windows.split;
      const bool is_test = d >= windows.split && d < windows.end;

      // 1. Decision at start of day before counting accesses.
      if (d > c && obj.size >= cfg.min_object_size_bytes) {
        const std::int64_t idle = d - last;
        const auto want = static_cast<std::size_t>(recency_desired_tier(idle, cfg.idle_days));
        if (want != cur) {
          const std::string& pair = pair_names[cur * n_tiers + want];
          ++total_transitions[pair];
          if (is_train || is_test) {
            const double mc = prices.move_cost(cur, want);
            if (is_train) {
              agg_train.move += mc;
              ++agg_train.trans[pair];
              cw.train.move += mc;
              ++cw.train.trans[pair];
            } else {
              agg_test.move += mc;
              ++agg_test.trans[pair];
              cw.test.move += mc;
              ++cw.test.trans[pair];
            }
          }
          cur = want;
        }
      }

      // Lookup access count for day d.
      while (acc_idx < obj.accesses.size() && obj.accesses[acc_idx].day < d) {
        ++acc_idx;
      }
      std::uint32_t y = 0;
      if (acc_idx < obj.accesses.size() && obj.accesses[acc_idx].day == d) {
        y = obj.accesses[acc_idx].count;
        ++acc_idx;
      }

      // 2 & 3. Storage and access costs.
      if (is_train || is_test) {
        const double sc = prices.storage[cur];
        const double ac = prices.access_cost(cur, y);
        const double lat = static_cast<double>(y) * latency_ms[cur];

        AccWindow& target_agg = is_test ? agg_test : agg_train;
        AccWindow& target_cls = is_test ? cw.test : cw.train;

        target_agg.storage += sc;
        target_agg.access += ac;
        target_agg.y += static_cast<std::int64_t>(y);
        target_agg.lat += lat;

        target_cls.storage += sc;
        target_cls.access += ac;
        target_cls.y += static_cast<std::int64_t>(y);
        target_cls.lat += lat;

        for (std::size_t j = 1; j < n_tiers; ++j) {
          if (cur >= j) {
            target_agg.cold[j] += static_cast<std::int64_t>(y);
            target_cls.cold[j] += static_cast<std::int64_t>(y);
          }
        }
      }

      // 4. Update last access day.
      if (y > 0) {
        last = d;
      }
    }

    if (obj.end_day >= windows.end) {
      ++living_count;
      ++final_counts[cur];
    }
  }

  std::vector<double> final_frac(n_tiers, 0.0);
  if (living_count > 0) {
    const auto living_f = static_cast<double>(living_count);
    for (std::size_t i = 0; i < n_tiers; ++i) {
      final_frac[i] = static_cast<double>(final_counts[i]) / living_f;
    }
  }

  std::map<std::string, ClassWindowMetrics> by_class;
  for (const auto& [cls, cw] : by_class_acc) {
    by_class.emplace(cls, ClassWindowMetrics{
                              .train = cw.train.finish(n_tiers),
                              .test = cw.test.finish(n_tiers),
                          });
  }

  return RecencyResult{
      .train = agg_train.finish(n_tiers),
      .test = agg_test.finish(n_tiers),
      .transitions = std::move(total_transitions),
      .final_tier_fraction = std::move(final_frac),
      .by_class = std::move(by_class),
  };
}

}  // namespace tiering::algo
