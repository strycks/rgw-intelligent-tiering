// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <cstdint>

#include "tiering/algo/go_rand.h"
#include "tiering/error.h"

namespace tiering::algo {

// Draws from Poisson(lam), using Knuth for lam < 30 and PTRS (Hormann 1993) for lam >= 30.
// Matches Go's internal/gen.SamplePoisson bit for bit when the result fits in int64_t; returns
// ErrorKind::kInvalid instead of overflowing when the sampled value cannot fit in int64_t.
Result<std::int64_t> sample_poisson(double lam, GoRand& rng);

// Draws from Lognormal(mu, sigma). Matches Go's internal/gen.SampleLognormal bit for bit.
double sample_lognormal(double mu, double sigma, GoRand& rng) noexcept;

// Draws from Pareto(xm, alpha). Matches Go's internal/gen.SamplePareto bit for bit.
double sample_pareto(double xm, double alpha, GoRand& rng) noexcept;

// Draws a geometric variable with mean >= 1. Matches Go's internal/gen.SampleGeometric bit for bit
// when representable; returns ErrorKind::kInvalid if 1.0 - 1.0 / mean rounds to 1.0 or the result
// cannot fit in int64_t.
Result<std::int64_t> sample_geometric(double mean, GoRand& rng);

}  // namespace tiering::algo
