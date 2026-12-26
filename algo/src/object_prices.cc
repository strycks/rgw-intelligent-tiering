// SPDX-License-Identifier: LGPL-2.1-or-later
#include "object_prices.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "tiering/algo/cost.h"

namespace tiering::algo {

ObjectPrices build_object_prices(const CostModel& cm, std::span<const std::string> tiers,
                                 std::int64_t size_bytes) {
  const std::size_t n = tiers.size();
  ObjectPrices prices{
      .num_tiers = n,
      .storage = std::vector<double>(n, 0.0),
      .access_unit = std::vector<double>(n, 0.0),
      .move = std::vector<double>(n * n, 0.0),
  };
  for (std::size_t t = 0; t < n; ++t) {
    prices.storage[t] = cm.storage_cost(size_bytes, tiers[t]);
    prices.access_unit[t] = cm.access_cost(size_bytes, tiers[t], 1);
  }
  for (std::size_t from_t = 0; from_t < n; ++from_t) {
    for (std::size_t to_t = 0; to_t < n; ++to_t) {
      if (from_t != to_t) {
        prices.move[from_t * n + to_t] = cm.move_cost(size_bytes, tiers[from_t], tiers[to_t]);
      }
    }
  }
  return prices;
}

}  // namespace tiering::algo
