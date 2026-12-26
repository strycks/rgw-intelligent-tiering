// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <cstdint>

#include "tiering/error.h"

namespace tiering {

// Computes the discrete EWMA score: S_n = alpha * delta + (1 - alpha)^k * prev.
// Inputs must satisfy prev >= 0 (finite), delta >= 0, k >= 1, and 0 < alpha < 1 (finite).
// Uses go_pow so results match the Go reference bit for bit.
// On failure returns ErrorKind::kInvalid with code EINVAL for invalid inputs or EDOM for an
// invalid computed score.
Result<double> ewma_update(double prev, std::int64_t delta, std::int64_t k, double alpha);

}  // namespace tiering
