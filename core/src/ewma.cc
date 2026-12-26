// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/ewma.h"

#include <cerrno>
#include <cmath>
#include <cstdint>

#include "tiering/error.h"
#include "tiering/go_math.h"

namespace tiering {

Result<double> ewma_update(double prev, std::int64_t delta, std::int64_t k, double alpha) {
  if (k < 1) {
    return fail(ErrorKind::kInvalid, "ewma elapsed days k must be >= 1", EINVAL);
  }
  if (delta < 0) {
    return fail(ErrorKind::kInvalid, "ewma delta must be >= 0", EINVAL);
  }
  if (alpha <= 0.0 || alpha >= 1.0 || std::isnan(alpha) || std::isinf(alpha)) {
    return fail(ErrorKind::kInvalid, "ewma alpha must be finite and in (0, 1)", EINVAL);
  }
  if (prev < 0.0 || std::isnan(prev) || std::isinf(prev)) {
    return fail(ErrorKind::kInvalid, "ewma previous score must be finite and >= 0", EINVAL);
  }

  const double decay = go_pow(1.0 - alpha, static_cast<double>(k));
  const double score = alpha * static_cast<double>(delta) + decay * prev;

  if (std::isnan(score) || std::isinf(score) || score < 0.0) {
    return fail(ErrorKind::kInvalid, "computed ewma score is invalid", EDOM);
  }

  return score;
}

}  // namespace tiering
