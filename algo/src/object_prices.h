// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "tiering/algo/cost.h"

namespace tiering::algo {

// Per-object tier prices looked up once from CostModel so day loops avoid map lookups.
struct ObjectPrices {
  std::size_t num_tiers = 0;
  std::vector<double> storage;      // [t]
  std::vector<double> access_unit;  // [t]
  std::vector<double> move;         // [prev_t * num_tiers + t]

  double access_cost(std::size_t t, std::uint32_t count) const noexcept {
    if (count == 0) {
      return 0.0;
    }
    return static_cast<double>(count) * access_unit[t];
  }

  double move_cost(std::size_t from_t, std::size_t to_t) const noexcept {
    return move[from_t * num_tiers + to_t];
  }
};

ObjectPrices build_object_prices(const CostModel& cm, std::span<const std::string> tiers,
                                 std::int64_t size_bytes);

}  // namespace tiering::algo
