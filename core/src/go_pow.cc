// SPDX-License-Identifier: LGPL-2.1-or-later
// Adapted from Go's standard library (go1.26.6, linux/amd64): math/pow.go, frexp.go, ldexp.go,
// modf.go, log_amd64.s and exp_amd64.s. See NOTICE for the Go, SunPro and SLEEF notices.
//
// Copyright 2009, 2010 The Go Authors. All rights reserved.
// Copyright (C) 1993 by Sun Microsystems, Inc. All rights reserved.
#include "tiering/go_pow.h"

#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>

namespace tiering {
namespace {

constexpr int kMask = 0x7FF;
constexpr int kShift = 52;
constexpr int kBias = 1023;
constexpr double kSmallestNormal = std::bit_cast<double>(std::uint64_t{0x0010000000000000ULL});
constexpr double kTwoTo52 = static_cast<double>(std::uint64_t{1} << 52);
constexpr double kTwoTo53 = static_cast<double>(std::uint64_t{1} << 53);
constexpr double kTwoTo63 = 9223372036854775808.0;
// Go's math.NaN() returns this exact quiet NaN bit pattern.
constexpr double kGoNaN = std::bit_cast<double>(std::uint64_t{0x7ff8000000000001ULL});

struct Normalized {
  double value;
  int exp;
};

Normalized normalize(double x) noexcept {
  if (std::fabs(x) < kSmallestNormal) {
    return {x * kTwoTo52, -52};
  }
  return {x, 0};
}

struct FrexpResult {
  double frac;
  int exp;
};

FrexpResult go_frexp(double f) noexcept {
  if (f == 0.0 || std::isinf(f) || std::isnan(f)) {
    return {f, 0};
  }
  const auto [norm, nexp] = normalize(f);
  std::uint64_t x = std::bit_cast<std::uint64_t>(norm);
  const int exp = nexp + static_cast<int>((x >> kShift) & kMask) - kBias + 1;
  x &= ~(static_cast<std::uint64_t>(kMask) << kShift);
  x |= static_cast<std::uint64_t>(-1 + kBias) << kShift;
  return {std::bit_cast<double>(x), exp};
}

double go_ldexp(double frac, int exp) noexcept {
  if (frac == 0.0 || std::isinf(frac) || std::isnan(frac)) {
    return frac;
  }
  const auto [norm, e] = normalize(frac);
  exp += e;
  std::uint64_t x = std::bit_cast<std::uint64_t>(norm);
  exp += static_cast<int>((x >> kShift) & kMask) - kBias;
  if (exp < -1075) {
    return std::copysign(0.0, norm);
  }
  if (exp > 1023) {
    return (norm < 0.0) ? -std::numeric_limits<double>::infinity()
                        : std::numeric_limits<double>::infinity();
  }
  double m = 1.0;
  if (exp < -1022) {
    exp += 53;
    m = 1.0 / kTwoTo53;
  }
  x &= ~(static_cast<std::uint64_t>(kMask) << kShift);
  x |= static_cast<std::uint64_t>(exp + kBias) << kShift;
  return m * std::bit_cast<double>(x);
}

struct ModfResult {
  double integer;
  double fractional;
};

ModfResult go_modf(double f) noexcept {
  const double integer = std::trunc(f);
  const double fractional = std::copysign(f - integer, f);
  return {integer, fractional};
}

bool is_odd_int(double x) noexcept {
  // Values at or above 2^53 are always even integers in float64; returning early also avoids
  // overflowing the int64_t conversion below.
  if (std::fabs(x) >= kTwoTo53) {
    return false;
  }
  const auto [xi, xf] = go_modf(x);
  return xf == 0.0 && (static_cast<std::int64_t>(xi) & 1) == 1;
}

// Mirrors Go's math/log_amd64.s, including treating subnormal exponents directly as biased 0
// without normalizing first, so fractional powers of subnormal bases match Go on linux/amd64.
double go_log_amd64(double x) noexcept {
  constexpr double kLogLn2Hi = std::bit_cast<double>(std::uint64_t{0x3fe62e42fee00000ULL});
  constexpr double kLogLn2Lo = std::bit_cast<double>(std::uint64_t{0x3dea39ef35793c76ULL});
  constexpr double kL1 = std::bit_cast<double>(std::uint64_t{0x3fe5555555555593ULL});
  constexpr double kL2 = std::bit_cast<double>(std::uint64_t{0x3fd999999997fa04ULL});
  constexpr double kL3 = std::bit_cast<double>(std::uint64_t{0x3fd2492494229359ULL});
  constexpr double kL4 = std::bit_cast<double>(std::uint64_t{0x3fcc71c51d8e78afULL});
  constexpr double kL5 = std::bit_cast<double>(std::uint64_t{0x3fc7466496cb03deULL});
  constexpr double kL6 = std::bit_cast<double>(std::uint64_t{0x3fc39a09d078c69fULL});
  constexpr double kL7 = std::bit_cast<double>(std::uint64_t{0x3fc2f112df3e5244ULL});
  constexpr double kHSqrt2 = std::bit_cast<double>(std::uint64_t{0x3fe6a09e667f3bcdULL});

  const std::uint64_t bits = std::bit_cast<std::uint64_t>(x);
  if ((bits & ~(std::uint64_t{1} << 63)) == 0) {
    return -std::numeric_limits<double>::infinity();
  }
  if (static_cast<std::int64_t>(bits) < 0) {
    return kGoNaN;
  }
  if (bits >= 0x7ff0000000000000ULL) {
    return x;
  }

  double f1 = std::bit_cast<double>((bits & 0x000fffffffffffffULL) | 0x3fe0000000000000ULL);
  double k = static_cast<double>(static_cast<std::int32_t>((bits >> 52) & 0x7ffULL) - 0x3fe);
  if (f1 < kHSqrt2) {
    k -= 1.0;
    f1 *= 2.0;
  }
  const double f = f1 - 1.0;
  const double s = f / (2.0 + f);
  const double s2 = s * s;
  const double s4 = s2 * s2;
  const double t1 = s2 * (kL1 + s4 * (kL3 + s4 * (kL5 + s4 * kL7)));
  const double t2 = s4 * (kL2 + s4 * (kL4 + s4 * kL6));
  const double r = t1 + t2;
  const double hfsq = 0.5 * f * f;
  return k * kLogLn2Hi - ((hfsq - (s * (hfsq + r) + k * kLogLn2Lo)) - f);
}

// Mirrors Go's math/exp_amd64.s AVX+FMA path using explicit std::fma so results stay identical
// even when compiled with -ffp-contract=off.
double go_exp_amd64_fma(double x) noexcept {
  constexpr double kLog2e = std::bit_cast<double>(std::uint64_t{0x3ff71547652b82feULL});
  constexpr double kLn2u = std::bit_cast<double>(std::uint64_t{0x3fe62e42fefa3000ULL});
  constexpr double kLn2l = std::bit_cast<double>(std::uint64_t{0x3d53de6af278ece6ULL});
  constexpr double kExpOverflow = std::bit_cast<double>(std::uint64_t{0x40862e42fefa39efULL});
  constexpr double kC0 = std::bit_cast<double>(std::uint64_t{0x3fe0000000000000ULL});
  constexpr double kC1 = std::bit_cast<double>(std::uint64_t{0x3ff0000000000000ULL});
  constexpr double kC2 = std::bit_cast<double>(std::uint64_t{0x4000000000000000ULL});
  constexpr double kC3 = std::bit_cast<double>(std::uint64_t{0x3fc5555555555555ULL});
  constexpr double kC4 = std::bit_cast<double>(std::uint64_t{0x3fa5555555555555ULL});
  constexpr double kC5 = std::bit_cast<double>(std::uint64_t{0x3f81111111111111ULL});
  constexpr double kC6 = std::bit_cast<double>(std::uint64_t{0x3f56c16c16c16c17ULL});
  constexpr double kC7 = std::bit_cast<double>(std::uint64_t{0x3f2a01a01a01a01aULL});
  constexpr double kC8 = std::bit_cast<double>(std::uint64_t{0x3efa01a01a01a01aULL});

  if (std::isnan(x)) {
    return x;
  }
  if (std::isinf(x)) {
    return x < 0.0 ? 0.0 : x;
  }
  if (x > kExpOverflow) {
    return std::numeric_limits<double>::infinity();
  }
  const double prod = kLog2e * x;
  // Guard before lrint so very negative inputs underflow cleanly without out-of-range conversion.
  if (prod < -1200.0) {
    return 0.0;
  }
  const auto exp_i = static_cast<int>(std::lrint(prod));
  const auto exp_d = static_cast<double>(exp_i);

  double r = std::fma(-kLn2u, exp_d, x);
  r = std::fma(-kLn2l, exp_d, r);
  r *= 0.0625;
  double p = kC8;
  p = std::fma(p, r, kC7);
  p = std::fma(p, r, kC6);
  p = std::fma(p, r, kC5);
  p = std::fma(p, r, kC4);
  p = std::fma(p, r, kC3);
  p = std::fma(p, r, kC0);
  p = std::fma(p, r, kC1);
  r = r * p;
  p = kC2 + r;
  r = r * p;
  p = kC2 + r;
  r = r * p;
  p = kC2 + r;
  r = r * p;
  p = kC2 + r;
  r = std::fma(r, p, kC1);

  int biased = exp_i + 0x3FF;
  if (biased <= 0) {
    if (biased < -52) {
      return 0.0;
    }
    const double scale1 = std::bit_cast<double>(static_cast<std::uint64_t>(biased + 0x3FE) << 52);
    r *= scale1;
    biased = 1;
  } else if (biased >= 0x7FF) {
    return std::numeric_limits<double>::infinity();
  }
  const double scale2 = std::bit_cast<double>(static_cast<std::uint64_t>(biased) << 52);
  return r * scale2;
}

}  // namespace

double go_pow(double x, double y) noexcept {
  if (y == 0.0 || x == 1.0) {
    return 1.0;
  }
  if (y == 1.0) {
    return x;
  }
  if (std::isnan(x) || std::isnan(y)) {
    return kGoNaN;
  }
  if (x == 0.0) {
    if (y < 0.0) {
      if (std::signbit(x) && is_odd_int(y)) {
        return -std::numeric_limits<double>::infinity();
      }
      return std::numeric_limits<double>::infinity();
    }
    if (y > 0.0) {
      if (std::signbit(x) && is_odd_int(y)) {
        return x;
      }
      return 0.0;
    }
  }
  if (std::isinf(y)) {
    if (x == -1.0) {
      return 1.0;
    }
    if ((std::fabs(x) < 1.0) == (y > 0.0)) {
      return 0.0;
    }
    return std::numeric_limits<double>::infinity();
  }
  if (std::isinf(x)) {
    if (x < 0.0) {
      return go_pow(1.0 / x, -y);
    }
    return y < 0.0 ? 0.0 : std::numeric_limits<double>::infinity();
  }
  if (y == 0.5) {
    return std::sqrt(x);
  }
  if (y == -0.5) {
    return 1.0 / std::sqrt(x);
  }

  auto [yi, yf] = go_modf(std::fabs(y));
  if (yf != 0.0 && x < 0.0) {
    return kGoNaN;
  }
  if (yi >= kTwoTo63) {
    if (x == -1.0) {
      return 1.0;
    }
    if ((std::fabs(x) < 1.0) == (y > 0.0)) {
      return 0.0;
    }
    return std::numeric_limits<double>::infinity();
  }

  double a1 = 1.0;
  int ae = 0;

  if (yf != 0.0) {
    if (yf > 0.5) {
      yf -= 1.0;
      yi += 1.0;
    }
    a1 = go_exp_amd64_fma(yf * go_log_amd64(x));
  }

  auto [x1, xe] = go_frexp(x);
  for (auto i = static_cast<std::int64_t>(yi); i != 0; i >>= 1) {
    // Stop before xe <<= 1 can overflow; ae already bounds the result outside float64 range.
    if (xe < -(1 << 12) || (1 << 12) < xe) {
      ae += xe;
      break;
    }
    if ((i & 1) == 1) {
      a1 *= x1;
      ae += xe;
    }
    x1 *= x1;
    xe <<= 1;
    if (x1 < 0.5) {
      x1 += x1;
      xe -= 1;
    }
  }

  if (y < 0.0) {
    a1 = 1.0 / a1;
    ae = -ae;
  }
  return go_ldexp(a1, ae);
}

}  // namespace tiering
