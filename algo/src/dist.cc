// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/algo/dist.h"

#include <cmath>
#include <cstdint>
#include <limits>
#include <random>

#include "tiering/error.h"

namespace tiering::algo {
namespace {

constexpr double kTwoTo63 = 9223372036854775808.0;
constexpr double kMaxUint32 = static_cast<double>(std::numeric_limits<std::uint32_t>::max());

}  // namespace

Result<std::int64_t> sample_poisson(double lam, std::mt19937_64& rng) {
  if (!std::isfinite(lam) || lam >= kTwoTo63) {
    return fail(ErrorKind::kInvalid, "poisson sample does not fit in int64");
  }
  if (lam <= 0.0) {
    return std::int64_t{0};
  }
  if (lam > kMaxUint32) {
    return fail(ErrorKind::kInvalid, "poisson mean exceeds uint32 max");
  }
  std::poisson_distribution<std::int64_t> dist(lam);
  return dist(rng);
}

double sample_lognormal(double mu, double sigma, std::mt19937_64& rng) {
  if (sigma == 0.0) {
    return std::exp(mu);
  }
  std::lognormal_distribution<double> dist(mu, sigma);
  return dist(rng);
}

double sample_pareto(double xm, double alpha, std::mt19937_64& rng) {
  std::uniform_real_distribution<double> dist(0.0, 1.0);
  double u = dist(rng);
  while (u >= 1.0) {
    u = dist(rng);
  }
  return xm / std::pow(1.0 - u, 1.0 / alpha);
}

Result<std::int64_t> sample_geometric(double mean, std::mt19937_64& rng) {
  if (!std::isfinite(mean)) {
    return fail(ErrorKind::kInvalid, "geometric mean must be finite");
  }
  if (mean <= 1.0) {
    return std::int64_t{1};
  }
  const double p = 1.0 / mean;
  if (1.0 - p == 1.0) {
    return fail(ErrorKind::kInvalid, "geometric mean is too large for float64 precision");
  }
  // std::geometric_distribution counts failures before the first success (support {0, 1, ...}),
  // whereas our mean parameter is for support {1, 2, ...}.
  std::geometric_distribution<std::int64_t> dist(p);
  const std::int64_t offset = dist(rng);
  if (offset == std::numeric_limits<std::int64_t>::max()) {
    return fail(ErrorKind::kInvalid, "geometric sample does not fit in int64");
  }
  return 1 + offset;
}

}  // namespace tiering::algo
