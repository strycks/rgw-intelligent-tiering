// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

namespace tiering {

struct LgammaResult {
  double lgamma;
  int sign;
};

// Computes x**y matching Go's math.Pow (go1.26.6, linux/amd64 with AVX+FMA) bit for bit.
// On an amd64 CPU without FMA, Go itself produces different last bits for fractional exponents;
// the integer exponents used for scoring are not affected.
double go_pow(double x, double y) noexcept;

// Computes ln(x) matching Go's math.Log (go1.26.6, linux/amd64) bit for bit.
double go_log(double x) noexcept;

// Computes ln(1+x) with Go math.Log1p rounding, including near zero.
double go_log1p(double x) noexcept;

// Computes e**x matching Go's math.Exp (go1.26.6, linux/amd64 with AVX+FMA) bit for bit.
double go_exp(double x) noexcept;

// Computes the natural logarithm and sign (-1 or +1) of Gamma(x), matching Go's math.Lgamma
// (go1.26.6, linux/amd64) bit for bit.
LgammaResult go_lgamma(double x) noexcept;

}  // namespace tiering
