// SPDX-License-Identifier: LGPL-2.1-or-later
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <format>
#include <unordered_map>
#include <vector>

#include "artifact_codec.h"
#include "tiering/algo/aggregate.h"
#include "tiering/algo/artifact.h"
#include "tiering/algo/config.h"
#include "tiering/algo/fast.h"
#include "tiering/error.h"
#include "tiering/ewma.h"
#include "tiering/go_math.h"
#include "tiering/policy.h"

namespace tiering::algo::fast {
Result<std::vector<double>> build_theta_grid(const ThetaGridConfig& cfg, const Policy& policy) {
  using artifact_detail::go_format_float_g;
  if (!std::isfinite(cfg.min) || !std::isfinite(cfg.max) || cfg.min <= 0 || cfg.max <= cfg.min) {
    return fail(ErrorKind::kInvalid,
                std::format("invalid theta_grid bounds: 0 < min < max required (min={}, max={})",
                            go_format_float_g(cfg.min), go_format_float_g(cfg.max)));
  }
  if (!std::isfinite(cfg.rel_step) || cfg.rel_step <= 0) {
    return fail(ErrorKind::kInvalid,
                "invalid theta_grid rel_step: must be > 0, got " + go_format_float_g(cfg.rel_step));
  }
  if (cfg.max_points < 2) {
    return fail(ErrorKind::kInvalid,
                std::format("invalid theta_grid max_points: must be >= 2, got {}", cfg.max_points));
  }
  const double ratio = 1 + cfg.rel_step;
  if (ratio == 1) {
    return fail(ErrorKind::kInvalid, "rel_step too small");
  }
  const double steps = (go_log(cfg.max) - go_log(cfg.min)) / go_log1p(cfg.rel_step);
  if (steps + 1 > static_cast<double>(cfg.max_points)) {
    return fail(ErrorKind::kInvalid,
                std::format("theta grid would need >= {:.0f} points, max_points {}",
                            std::ceil(steps) + 1, cfg.max_points));
  }
  std::vector<double> grid;
  const auto last = static_cast<std::size_t>(steps + 1e-9);
  // Generated points must be distinct even before merging policy thresholds.
  if (last >= grid.max_size()) {
    return fail(ErrorKind::kInvalid, "theta grid too large for allocation");
  }
  if (policy.tiers.size() == 3 && last >= 2048) {
    if (last >= 4294967295ULL) {
      return fail(ErrorKind::kInvalid, "theta grid too large for allocation");
    }
    return fail(ErrorKind::kInvalid,
                std::format("theta grid size squared {} exceeds 4,194,304 for T=3",
                            (last + 1) * (last + 1)));
  }
  grid.reserve(last + 1);
  for (std::size_t k = 0; k <= last; ++k) {
    double value = cfg.min * go_pow(ratio, static_cast<double>(k));
    if (k && !(value > grid.back())) {
      return fail(ErrorKind::kInvalid, std::format("theta grid does not increase at k={}", k));
    }
    grid.push_back(value);
  }
  grid.push_back(cfg.max);
  auto include = [&](double value) {
    if (value > 0 && std::isfinite(value)) {
      grid.push_back(value);
    }
  };
  for (double value : cfg.extra) {
    include(value);
  }
  for (std::size_t j = 1; j < policy.tiers.size(); ++j) {
    include(policy.tiers[j - 1].min_score);
  }
  std::sort(grid.begin(), grid.end());
  grid.erase(std::unique(grid.begin(), grid.end()), grid.end());
  if (grid.size() > static_cast<std::size_t>(cfg.max_points)) {
    return fail(ErrorKind::kInvalid, std::format("theta grid length {} exceeds max_points {}",
                                                 grid.size(), cfg.max_points));
  }
  if (policy.tiers.size() == 3 && grid.size() > 2048) {
    return fail(ErrorKind::kInvalid,
                std::format("theta grid size squared {} exceeds 4,194,304 for T=3",
                            grid.size() * grid.size()));
  }
  return grid;
}

Result<OutOfRangeStats> count_out_of_range(const Dataset& data, double alpha, double min,
                                           double max, std::int64_t minimum, Windows windows) {
  OutOfRangeStats stats;
  for (const auto& obj : data.objects) {
    if (obj.size < minimum) {
      continue;
    }
    std::unordered_map<std::int64_t, std::uint32_t> counts;
    for (auto access : obj.accesses) {
      counts[access.day] = access.count;
    }
    double score = 0;
    for (auto day = obj.create_day; day < obj.end_day; ++day) {
      if (day > obj.create_day && day >= windows.train_start && day < windows.split) {
        ++stats.records;
        if (score == 0) {
          ++stats.zero;
        } else if (score < min) {
          ++stats.below_min;
        } else if (score > max) {
          ++stats.above_max;
        }
      }
      auto next = ewma_update(score, counts.contains(day) ? counts.at(day) : 0U, 1, alpha);
      if (!next) {
        return fail(next.error().kind,
                    std::format("ewma update obj {} day {}: {}", obj.id, day, next.error().message),
                    next.error().code);
      }
      score = *next;
    }
  }
  return stats;
}
}  // namespace tiering::algo::fast
