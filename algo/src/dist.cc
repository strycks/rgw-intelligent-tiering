// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/algo/dist.h"

#include <cmath>
#include <cstdint>
#include <expected>
#include <limits>
#include <string>
#include <string_view>

#include "tiering/algo/go_rand.h"
#include "tiering/error.h"
#include "tiering/go_math.h"

namespace tiering::algo {
namespace {

constexpr double kTwoTo63 = 9223372036854775808.0;

Result<std::int64_t> checked_to_int64(double value, std::string_view name) {
  if (!std::isfinite(value) ||
      value < static_cast<double>(std::numeric_limits<std::int64_t>::min()) || value >= kTwoTo63) {
    return fail(ErrorKind::kInvalid, std::string(name) + " sample does not fit in int64");
  }
  return static_cast<std::int64_t>(value);
}

}  // namespace

Result<std::int64_t> sample_poisson(double lam, GoRand& rng) {
  if (lam <= 0.0) {
    return std::int64_t{0};
  }
  if (lam < 30.0) {
    // Knuth's algorithm.
    const double l = go_exp(-lam);
    std::int64_t k = 0;
    double p = 1.0;
    for (;;) {
      ++k;
      p *= rng.float64();
      if (p <= l) {
        return k - 1;
      }
    }
  }

  // PTRS (Hormann 1993).
  const double smam = lam;
  const double b = 0.931 + 2.53 * std::sqrt(smam);
  const double a = -0.059 + 0.02483 * b;
  const double vr = 0.9277 - 3.6224 / (b - 2.0);
  const double alpha = 1.1239 + 1.1328 / (b - 3.4);

  for (;;) {
    const double u = rng.float64() - 0.5;
    const double v = rng.float64();
    const double us = 0.5 - std::fabs(u);
    const double k = std::floor((2.0 * a / us + b) * u + smam + 0.43);
    if (us >= 0.07 && v <= vr) {
      return checked_to_int64(k, "poisson");
    }
    if (k < 0.0 || (us < 0.013 && v > us)) {
      continue;
    }
    const double lhs = go_log(v * alpha / (a / (us * us) + b));
    const double lg = go_lgamma(k + 1.0).lgamma;
    const double rhs = -smam + k * go_log(smam) - lg;
    if (lhs <= rhs) {
      return checked_to_int64(k, "poisson");
    }
  }
}

double sample_lognormal(double mu, double sigma, GoRand& rng) noexcept {
  const double z = rng.norm_float64();
  return go_exp(mu + sigma * z);
}

double sample_pareto(double xm, double alpha, GoRand& rng) noexcept {
  double u = rng.float64();
  while (u >= 1.0) {
    u = rng.float64();
  }
  return xm / go_pow(1.0 - u, 1.0 / alpha);
}

Result<std::int64_t> sample_geometric(double mean, GoRand& rng) {
  if (mean <= 1.0) {
    return std::int64_t{1};
  }
  const double p = 1.0 / mean;
  const double denom = go_log(1.0 - p);
  if (denom == 0.0) {
    return fail(ErrorKind::kInvalid, "geometric mean is too large for float64 precision");
  }
  double u = rng.float64();
  while (u <= 0.0 || u >= 1.0) {
    u = rng.float64();
  }
  const double raw = std::floor(go_log(1.0 - u) / denom);
  const auto offset = checked_to_int64(raw, "geometric");
  if (!offset) {
    return std::unexpected(offset.error());
  }
  if (*offset == std::numeric_limits<std::int64_t>::max()) {
    return fail(ErrorKind::kInvalid, "geometric sample does not fit in int64");
  }
  const std::int64_t k = 1 + *offset;
  return k < 1 ? std::int64_t{1} : k;
}

}  // namespace tiering::algo
