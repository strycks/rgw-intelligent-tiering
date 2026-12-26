// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/algo/viterbi.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <limits>
#include <span>
#include <string>
#include <unordered_map>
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

struct DpState {
  double total_cost = 0.0;
  double storage_cost = 0.0;
  double access_cost = 0.0;
  double move_cost = 0.0;
  std::int64_t transitions = 0;
};

class AccessLookup {
 public:
  explicit AccessLookup(const std::vector<DayCount>& accesses) : sorted_(accesses) {
    bool strictly_sorted = true;
    for (std::size_t i = 1; i < accesses.size(); ++i) {
      if (accesses[i].day <= accesses[i - 1].day) {
        strictly_sorted = false;
        break;
      }
    }
    if (!strictly_sorted) {
      use_map_ = true;
      map_.reserve(accesses.size());
      for (const auto& acc : accesses) {
        map_[acc.day] = acc.count;
      }
    }
  }

  std::uint32_t next(std::int64_t day) noexcept {
    if (use_map_) {
      const auto it = map_.find(day);
      return it == map_.end() ? 0 : it->second;
    }
    while (idx_ < sorted_.size() && sorted_[idx_].day < day) {
      ++idx_;
    }
    if (idx_ < sorted_.size() && sorted_[idx_].day == day) {
      const std::uint32_t count = sorted_[idx_].count;
      ++idx_;
      return count;
    }
    return 0;
  }

  void reset() noexcept { idx_ = 0; }

 private:
  const std::vector<DayCount>& sorted_;
  std::size_t idx_ = 0;
  bool use_map_ = false;
  std::unordered_map<std::int64_t, std::uint32_t> map_;
};

bool active_window(const Object& obj, std::int64_t window_start, std::int64_t window_end,
                   std::int64_t num_tiers, int initial_tier_idx, std::int64_t& act_start,
                   std::int64_t& act_end) noexcept {
  act_start = std::max(window_start, obj.create_day);
  act_end = std::min(window_end, obj.end_day);
  if (act_start >= act_end) {
    return false;
  }
  return initial_tier_idx >= 0 && static_cast<std::int64_t>(initial_tier_idx) < num_tiers;
}

}  // namespace

ViterbiObjectResult solve_object(const Object& obj, const CostModel& cm,
                                 std::span<const std::string> tiers, std::int64_t window_start,
                                 std::int64_t window_end, int initial_tier_idx, bool free_start) {
  std::int64_t act_start = 0;
  std::int64_t act_end = 0;
  const std::size_t num_tiers = tiers.size();
  if (!active_window(obj, window_start, window_end, static_cast<std::int64_t>(num_tiers),
                     initial_tier_idx, act_start, act_end)) {
    return {};
  }

  const auto i0 = static_cast<std::size_t>(initial_tier_idx);
  const ObjectPrices prices = build_object_prices(cm, tiers, obj.size);
  AccessLookup accesses(obj.accesses);

  const std::int64_t num_days = act_end - act_start;
  const std::uint32_t first_y = accesses.next(act_start);

  std::vector<DpState> curr(num_tiers);
  std::vector<DpState> next(num_tiers);
  for (std::size_t t = 0; t < num_tiers; ++t) {
    const double sc = prices.storage[t];
    const double ac = prices.access_cost(t, first_y);
    double mc = 0.0;
    std::int64_t trans = 0;
    if (!free_start && t != i0) {
      mc = prices.move_cost(i0, t);
      trans = 1;
    }
    curr[t] = DpState{
        .total_cost = (sc + ac) + mc,
        .storage_cost = sc,
        .access_cost = ac,
        .move_cost = mc,
        .transitions = trans,
    };
  }

  for (std::int64_t step_idx = 1; step_idx < num_days; ++step_idx) {
    const std::int64_t d = act_start + step_idx;
    const std::uint32_t y = accesses.next(d);

    for (std::size_t t = 0; t < num_tiers; ++t) {
      const double sc = prices.storage[t];
      const double ac = prices.access_cost(t, y);
      const double day_cost = sc + ac;

      double best_cost = std::numeric_limits<double>::infinity();
      std::size_t best_prev = 0;
      double best_mc = 0.0;
      std::int64_t best_trans = 0;

      for (std::size_t prev_t = 0; prev_t < num_tiers; ++prev_t) {
        double mc = 0.0;
        std::int64_t trans = 0;
        if (prev_t != t) {
          mc = prices.move_cost(prev_t, t);
          trans = 1;
        }
        const double cand_cost = (curr[prev_t].total_cost + mc) + day_cost;
        // Strict < breaks ties toward the smallest tier index while iterating upward.
        if (cand_cost < best_cost) {
          best_cost = cand_cost;
          best_prev = prev_t;
          best_mc = mc;
          best_trans = trans;
        }
      }

      next[t] = DpState{
          .total_cost = best_cost,
          .storage_cost = curr[best_prev].storage_cost + sc,
          .access_cost = curr[best_prev].access_cost + ac,
          .move_cost = curr[best_prev].move_cost + best_mc,
          .transitions = curr[best_prev].transitions + best_trans,
      };
    }
    std::swap(curr, next);
  }

  std::size_t best_last_t = 0;
  double min_final_cost = curr[0].total_cost;
  for (std::size_t t = 1; t < num_tiers; ++t) {
    if (curr[t].total_cost < min_final_cost) {
      min_final_cost = curr[t].total_cost;
      best_last_t = t;
    }
  }

  return ViterbiObjectResult{
      .total_cost = curr[best_last_t].total_cost,
      .storage_cost = curr[best_last_t].storage_cost,
      .access_cost = curr[best_last_t].access_cost,
      .move_cost = curr[best_last_t].move_cost,
      .transitions = curr[best_last_t].transitions,
      .path = {},
      .steps = {},
  };
}

std::pair<ViterbiObjectResult, std::vector<int>> solve_object_path(
    const Object& obj, const CostModel& cm, std::span<const std::string> tiers,
    std::int64_t window_start, std::int64_t window_end, int initial_tier_idx, bool free_start) {
  std::int64_t act_start = 0;
  std::int64_t act_end = 0;
  const std::size_t num_tiers = tiers.size();
  if (!active_window(obj, window_start, window_end, static_cast<std::int64_t>(num_tiers),
                     initial_tier_idx, act_start, act_end)) {
    return {{}, {}};
  }

  const auto i0 = static_cast<std::size_t>(initial_tier_idx);
  const ObjectPrices prices = build_object_prices(cm, tiers, obj.size);
  AccessLookup accesses(obj.accesses);

  const auto num_days = static_cast<std::size_t>(act_end - act_start);
  std::vector<DPStep> steps(num_days);

  const std::uint32_t first_y = accesses.next(act_start);
  steps[0] = DPStep{
      .day = act_start,
      .costs = std::vector<double>(num_tiers, 0.0),
      .prev = std::vector<int>(num_tiers, initial_tier_idx),
  };
  for (std::size_t t = 0; t < num_tiers; ++t) {
    const double sc = prices.storage[t];
    const double ac = prices.access_cost(t, first_y);
    double mc = 0.0;
    if (!free_start && t != i0) {
      mc = prices.move_cost(i0, t);
    }
    steps[0].costs[t] = (sc + ac) + mc;
  }

  for (std::size_t step_idx = 1; step_idx < num_days; ++step_idx) {
    const std::int64_t d = act_start + static_cast<std::int64_t>(step_idx);
    const std::uint32_t y = accesses.next(d);

    steps[step_idx] = DPStep{
        .day = d,
        .costs = std::vector<double>(num_tiers, 0.0),
        .prev = std::vector<int>(num_tiers, 0),
    };

    for (std::size_t t = 0; t < num_tiers; ++t) {
      const double sc = prices.storage[t];
      const double ac = prices.access_cost(t, y);
      const double day_cost = sc + ac;

      double best_cost = std::numeric_limits<double>::infinity();
      int best_prev = 0;

      for (std::size_t prev_t = 0; prev_t < num_tiers; ++prev_t) {
        double mc = 0.0;
        if (prev_t != t) {
          mc = prices.move_cost(prev_t, t);
        }
        const double cand_cost = (steps[step_idx - 1].costs[prev_t] + mc) + day_cost;
        if (cand_cost < best_cost) {
          best_cost = cand_cost;
          best_prev = static_cast<int>(prev_t);
        }
      }

      steps[step_idx].costs[t] = best_cost;
      steps[step_idx].prev[t] = best_prev;
    }
  }

  std::size_t best_last_t = 0;
  double min_final_cost = steps[num_days - 1].costs[0];
  for (std::size_t t = 1; t < num_tiers; ++t) {
    if (steps[num_days - 1].costs[t] < min_final_cost) {
      min_final_cost = steps[num_days - 1].costs[t];
      best_last_t = t;
    }
  }

  std::vector<int> path(num_days, 0);
  int curr_t = static_cast<int>(best_last_t);
  for (std::size_t step_idx = num_days; step_idx-- > 0;) {
    path[step_idx] = curr_t;
    curr_t = steps[step_idx].prev[static_cast<std::size_t>(curr_t)];
  }

  ViterbiObjectResult res{
      .total_cost = min_final_cost,
      .storage_cost = 0.0,
      .access_cost = 0.0,
      .move_cost = 0.0,
      .transitions = 0,
      .path = path,
      .steps = std::move(steps),
  };

  accesses.reset();
  for (std::size_t step_idx = 0; step_idx < num_days; ++step_idx) {
    const std::int64_t d = act_start + static_cast<std::int64_t>(step_idx);
    const std::uint32_t y = accesses.next(d);
    const auto t = static_cast<std::size_t>(path[step_idx]);

    res.storage_cost += prices.storage[t];
    res.access_cost += prices.access_cost(t, y);

    if (step_idx == 0) {
      if (!free_start && t != i0) {
        res.move_cost += prices.move_cost(i0, t);
        ++res.transitions;
      }
    } else {
      const auto prev_t = static_cast<std::size_t>(path[step_idx - 1]);
      if (prev_t != t) {
        res.move_cost += prices.move_cost(prev_t, t);
        ++res.transitions;
      }
    }
  }

  return {std::move(res), std::move(path)};
}

ViterbiResult solve_dataset(const Dataset& ds, const CostModel& cm,
                            std::span<const std::string> tiers, std::int64_t window_start,
                            std::int64_t window_end, int initial_tier_idx) {
  ViterbiResult total;
  for (const auto& obj : ds.objects) {
    // Objects created strictly before the window starts may pick their initial tier for free.
    const bool free_start = obj.create_day < window_start;
    const ViterbiObjectResult res =
        solve_object(obj, cm, tiers, window_start, window_end, initial_tier_idx, free_start);
    total.total_cost += res.total_cost;
    total.storage_cost += res.storage_cost;
    total.access_cost += res.access_cost;
    total.move_cost += res.move_cost;
    total.transitions += res.transitions;
  }
  return total;
}

Result<OPTData> compute_opt_summary(const Dataset& ds, const CostModel& cm,
                                    std::span<const std::string> tiers, int initial_tier_idx,
                                    const std::string& initial_tier_name, const Windows& windows,
                                    const std::filesystem::path& out_path) {
  const ViterbiResult train_opt =
      solve_dataset(ds, cm, tiers, windows.train_start, windows.split, initial_tier_idx);
  const ViterbiResult test_opt =
      solve_dataset(ds, cm, tiers, windows.split, windows.end, initial_tier_idx);
  const ViterbiResult full_opt =
      solve_dataset(ds, cm, tiers, windows.train_start, windows.end, initial_tier_idx);

  OPTData summary{
      .schema = std::string(kSchemaOptV2),
      .category = {},
      .tiers = std::vector<std::string>(tiers.begin(), tiers.end()),
      .initial_tier = initial_tier_name,
      .windows =
          OPTWindows{
              .train_start = windows.train_start,
              .split = windows.split,
              .end = windows.end,
          },
      .train =
          OPTMetric{
              .total = train_opt.total_cost,
              .storage = train_opt.storage_cost,
              .access = train_opt.access_cost,
              .move = train_opt.move_cost,
              .transitions = train_opt.transitions,
          },
      .test =
          OPTMetric{
              .total = test_opt.total_cost,
              .storage = test_opt.storage_cost,
              .access = test_opt.access_cost,
              .move = test_opt.move_cost,
              .transitions = test_opt.transitions,
          },
      .full =
          OPTMetric{
              .total = full_opt.total_cost,
              .storage = full_opt.storage_cost,
              .access = full_opt.access_cost,
              .move = full_opt.move_cost,
              .transitions = full_opt.transitions,
          },
  };

  if (!out_path.empty()) {
    if (auto ok = write_artifact(out_path, summary); !ok) {
      return std::unexpected(ok.error());
    }
  }

  return summary;
}

}  // namespace tiering::algo
