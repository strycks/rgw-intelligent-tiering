// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <cstdint>
#include <random>

#include "tiering/error.h"

namespace tiering::algo {

// Draws from Poisson(lam) using std::poisson_distribution<std::int64_t>.
// Returns 0 when lam <= 0. Rejects non-finite means, means >= 2^63, and means above uint32 max
// before sampling. Not thread-safe on libstdc++, which calls lgamma (global signgam).
Result<std::int64_t> sample_poisson(double lam, std::mt19937_64& rng);

// Draws from Lognormal(mu, sigma) using std::lognormal_distribution<double>.
// Returns exp(mu) when sigma == 0.
double sample_lognormal(double mu, double sigma, std::mt19937_64& rng);

// Draws from Pareto(xm, alpha) using std::uniform_real_distribution<double>.
double sample_pareto(double xm, double alpha, std::mt19937_64& rng);

// Draws a geometric variable with mean >= 1 (support {1, 2, ...}) using
// std::geometric_distribution<std::int64_t>(1 / mean). Returns 1 when mean <= 1; returns
// ErrorKind::kInvalid if mean is non-finite, if 1.0 - 1.0 / mean rounds to 1.0, or if the result
// cannot fit in int64_t.
Result<std::int64_t> sample_geometric(double mean, std::mt19937_64& rng);

}  // namespace tiering::algo
