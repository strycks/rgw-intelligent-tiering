// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

namespace tiering {

// Computes x**y matching Go's math.Pow (go1.26.6, linux/amd64 with AVX+FMA) bit for bit.
// On an amd64 CPU without FMA, Go itself produces different last bits for fractional exponents;
// the integer exponents used for scoring are not affected.
// glibc pow uses a different algorithm and rounding than Go, producing differences up to
// hundreds of thousands of ULPs for large integer exponents and for fractional exponents.
double go_pow(double x, double y) noexcept;

}  // namespace tiering
