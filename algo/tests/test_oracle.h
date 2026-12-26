// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <cstdint>
#include <span>
#include <string>

#include "tiering/algo/aggregate.h"
#include "tiering/algo/artifact.h"
#include "tiering/algo/cost.h"
#include "tiering/error.h"

namespace tiering::algo {

// Runs the direct daily causal simulation over [window_start, window_end) using ewma_update,
// desired_tier, and CostModel. Test-only reference oracle for checking faster simulators.
Result<WindowMetrics> simulate_window_oracle(const Dataset& ds, const CostModel& cm,
                                             std::span<const std::string> tiers,
                                             int initial_tier_idx, double alpha,
                                             std::span<const double> theta,
                                             std::int64_t min_object_size_bytes,
                                             std::int64_t window_start, std::int64_t window_end);

}  // namespace tiering::algo
