// SPDX-License-Identifier: LGPL-2.1-or-later
#include "test_oracle.h"

#include <cstddef>
#include <cstdint>
#include <format>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "tiering/algo/aggregate.h"
#include "tiering/algo/artifact.h"
#include "tiering/algo/cost.h"
#include "tiering/error.h"
#include "tiering/ewma.h"
#include "tiering/policy.h"

namespace tiering::algo {

Result<WindowMetrics> simulate_window_oracle(const Dataset& ds, const CostModel& cm,
                                             std::span<const std::string> tiers,
                                             int initial_tier_idx, double alpha,
                                             std::span<const double> theta,
                                             std::int64_t min_object_size_bytes,
                                             std::int64_t window_start, std::int64_t window_end) {
  const std::size_t num_tiers = tiers.size();
  if (num_tiers < 2) {
    return fail(ErrorKind::kInvalid,
                std::format("oracle requires at least 2 tiers, got {}", num_tiers));
  }
  if (initial_tier_idx < 0 || static_cast<std::size_t>(initial_tier_idx) >= num_tiers) {
    const std::string msg = std::format("oracle initial tier index {} out of bounds [0, {})",
                                        initial_tier_idx, num_tiers);
    return fail(ErrorKind::kInvalid, msg);
  }

  Policy pol;
  pol.ewma_alpha = alpha;
  pol.tiers.reserve(num_tiers);
  std::vector<double> latency_ms(num_tiers, 0.0);
  for (std::size_t t = 0; t < num_tiers; ++t) {
    const double min_score = t < theta.size() ? theta[t] : 0.0;
    pol.tiers.push_back(Tier{
        .storage_class = tiers[t],
        .also_matches = {},
        .min_score = min_score,
    });
    const auto it = cm.tiers.find(tiers[t]);
    if (it != cm.tiers.end()) {
      latency_ms[t] = static_cast<double>(it->second.latency_ms);
    }
  }

  double storage_total = 0.0;
  double access_total = 0.0;
  double move_total = 0.0;
  std::uint64_t total_accesses = 0;
  double total_latency = 0.0;
  std::vector<std::uint64_t> cold_accesses(num_tiers - 1, 0);
  std::vector<std::int64_t> record_count(num_tiers, 0);
  std::int64_t total_records = 0;
  std::map<std::string, std::int64_t> transitions;

  const auto i0 = static_cast<std::size_t>(initial_tier_idx);

  for (const auto& obj : ds.objects) {
    const std::int64_t c = obj.create_day;
    const std::int64_t e = obj.end_day;
    const std::int64_t z = obj.size;
    const bool is_small = z < min_object_size_bytes;

    std::unordered_map<std::int64_t, std::uint32_t> access_map;
    access_map.reserve(obj.accesses.size());
    for (const auto& acc : obj.accesses) {
      access_map[acc.day] = acc.count;
    }

    auto lookup_y = [&](std::int64_t day) -> std::uint32_t {
      const auto it = access_map.find(day);
      return it == access_map.end() ? 0 : it->second;
    };

    double s_prev = 0.0;
    double s_prev_prev = 0.0;

    // Day c
    const std::uint32_t y_c = lookup_y(c);
    const auto s_c = ewma_update(0.0, static_cast<std::int64_t>(y_c), 1, alpha);
    if (!s_c) {
      return fail(ErrorKind::kInvalid,
                  std::format("oracle ewma day {} obj {}: {}", c, obj.id, s_c.error().message));
    }

    if (c >= window_start && c < window_end) {
      storage_total += cm.storage_cost(z, tiers[i0]);
      access_total += cm.access_cost(z, tiers[i0], y_c);
      total_accesses += static_cast<std::uint64_t>(y_c);
      total_latency += static_cast<double>(y_c) * latency_ms[i0];
      for (std::size_t j = 1; j < num_tiers; ++j) {
        if (i0 >= j) {
          cold_accesses[j - 1] += static_cast<std::uint64_t>(y_c);
        }
      }
    }

    s_prev = *s_c;

    // Days c+1 .. e-1
    for (std::int64_t d = c + 1; d < e; ++d) {
      const std::uint32_t y_d = lookup_y(d);
      const auto s_next = ewma_update(s_prev, static_cast<std::int64_t>(y_d), 1, alpha);
      if (!s_next) {
        const std::string msg =
            std::format("oracle ewma day {} obj {}: {}", d, obj.id, s_next.error().message);
        return fail(ErrorKind::kInvalid, msg);
      }

      const std::size_t cur_tier =
          is_small ? i0 : static_cast<std::size_t>(desired_tier(pol, s_prev));
      std::size_t prev_tier = i0;
      if (d != c + 1 && !is_small) {
        prev_tier = static_cast<std::size_t>(desired_tier(pol, s_prev_prev));
      }

      if (d >= window_start && d < window_end) {
        storage_total += cm.storage_cost(z, tiers[cur_tier]);
        access_total += cm.access_cost(z, tiers[cur_tier], y_d);
        total_accesses += static_cast<std::uint64_t>(y_d);
        total_latency += static_cast<double>(y_d) * latency_ms[cur_tier];
        for (std::size_t j = 1; j < num_tiers; ++j) {
          if (cur_tier >= j) {
            cold_accesses[j - 1] += static_cast<std::uint64_t>(y_d);
          }
        }

        if (!is_small) {
          ++record_count[cur_tier];
          ++total_records;
        }

        if (prev_tier != cur_tier) {
          move_total += cm.move_cost(z, tiers[prev_tier], tiers[cur_tier]);
          ++transitions[tiers[prev_tier] + "->" + tiers[cur_tier]];
        }
      }

      s_prev_prev = s_prev;
      s_prev = *s_next;
    }
  }

  std::vector<double> cold_ratio(num_tiers - 1, 0.0);
  double mean_latency = 0.0;
  if (total_accesses > 0) {
    const auto denom = static_cast<double>(total_accesses);
    for (std::size_t j = 0; j < num_tiers - 1; ++j) {
      cold_ratio[j] = static_cast<double>(cold_accesses[j]) / denom;
    }
    mean_latency = total_latency / denom;
  }

  std::vector<double> tier_frac(num_tiers, 0.0);
  if (total_records > 0) {
    const auto denom = static_cast<double>(total_records);
    for (std::size_t t = 0; t < num_tiers; ++t) {
      tier_frac[t] = static_cast<double>(record_count[t]) / denom;
    }
  }

  return WindowMetrics{
      .total = (storage_total + access_total) + move_total,
      .storage = storage_total,
      .access = access_total,
      .move = move_total,
      .eval = 0.0,
      .cold_access_ratio = std::move(cold_ratio),
      .mean_latency_ms = mean_latency,
      .transitions = std::move(transitions),
      .eval_jobs = 0,
      .tier_fraction = std::move(tier_frac),
      .ratio_to_opt = std::nullopt,
  };
}

}  // namespace tiering::algo
