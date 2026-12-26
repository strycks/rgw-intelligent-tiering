// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <cstdint>
#include <format>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "object_prices.h"
#include "tiering/algo/aggregate.h"
#include "tiering/algo/config.h"
#include "tiering/algo/cost.h"
#include "tiering/error.h"
#include "tiering/ewma.h"

namespace tiering::algo::fast::detail {

struct Day {
  const ObjectPrices& prices;
  std::span<const double> latency;
  std::int64_t size;
  std::uint32_t count;
  bool constant;
  bool initial;
  double previous;
  double current;
};

// Both evaluators charge today using yesterday's score, including at the split.
// Keep two scores so that even the first billed day can incur a move after warmup.
template <class Window>
Result<void> accumulate_days(const Dataset& data, const CostModel& model,
                             std::span<const std::string> tiers, double alpha, std::int64_t minimum,
                             Windows windows, std::string_view context, Window& train,
                             Window& test) {
  std::vector<double> latency;
  latency.reserve(tiers.size());
  for (const auto& name : tiers) {
    const auto it = model.tiers.find(name);
    latency.push_back(it == model.tiers.end() ? 0.0 : static_cast<double>(it->second.latency_ms));
  }
  for (const auto& obj : data.objects) {
    const auto prices = build_object_prices(model, tiers, obj.size);
    std::unordered_map<std::int64_t, std::uint32_t> counts;
    for (auto access : obj.accesses) {
      counts[access.day] = access.count;
    }
    double previous = 0, current = 0;
    for (auto day = obj.create_day; day < obj.end_day; ++day) {
      auto it = counts.find(day);
      const auto count = it == counts.end() ? 0U : it->second;
      auto next = ewma_update(current, count, 1, alpha);
      if (!next) {
        return fail(next.error().kind,
                    std::format("{} obj {} day {}: {}", context, obj.id, day, next.error().message),
                    next.error().code);
      }
      if (day >= windows.train_start && day < windows.end) {
        auto& window = day < windows.split ? train : test;
        window.add(Day{prices, latency, obj.size, count,
                       day == obj.create_day || obj.size < minimum, day == obj.create_day + 1,
                       previous, current});
      }
      previous = current;
      current = *next;
    }
  }
  return {};
}

}  // namespace tiering::algo::fast::detail
