// SPDX-License-Identifier: LGPL-2.1-or-later
// Adapted from Go's standard library (go1.26.6, linux/amd64): math/pow.go, frexp.go, ldexp.go,
// modf.go, mod.go, sin.go, lgamma.go, log1p.go, log_amd64.s and exp_amd64.s.
// See NOTICE for the Go, SunPro, Cephes and SLEEF notices.
//
// Copyright 2009, 2010, 2011 The Go Authors. All rights reserved.
// Copyright (C) 1993 by Sun Microsystems, Inc. All rights reserved.
#include "tiering/go_math.h"

#include <array>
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
constexpr double kTwoTo58 = static_cast<double>(std::uint64_t{1} << 58);
constexpr double kTwoTo63 = 9223372036854775808.0;
constexpr double kPi = std::bit_cast<double>(std::uint64_t{0x400921fb54442d18ULL});
// Go's math.NaN() returns this exact quiet NaN bit pattern.
constexpr double kGoNaN = std::bit_cast<double>(std::uint64_t{0x7ff8000000000001ULL});

constexpr double from_bits(std::uint64_t bits) noexcept { return std::bit_cast<double>(bits); }

constexpr double kLogLn2Hi = from_bits(0x3fe62e42fee00000ULL);
constexpr double kLogLn2Lo = from_bits(0x3dea39ef35793c76ULL);
constexpr double kL1 = from_bits(0x3fe5555555555593ULL);
constexpr double kL2 = from_bits(0x3fd999999997fa04ULL);
constexpr double kL3 = from_bits(0x3fd2492494229359ULL);
constexpr double kL4 = from_bits(0x3fcc71c51d8e78afULL);
constexpr double kL5 = from_bits(0x3fc7466496cb03deULL);
constexpr double kL6 = from_bits(0x3fc39a09d078c69fULL);
constexpr double kL7 = from_bits(0x3fc2f112df3e5244ULL);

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

double go_mod(double x, double y) noexcept {
  if (y == 0.0 || std::isinf(x) || std::isnan(x) || std::isnan(y)) {
    return kGoNaN;
  }
  y = std::fabs(y);

  const auto [yfr, yexp] = go_frexp(y);
  double r = x < 0.0 ? -x : x;
  while (r >= y) {
    auto [rfr, rexp] = go_frexp(r);
    if (rfr < yfr) {
      rexp -= 1;
    }
    r -= go_ldexp(y, rexp - yexp);
  }
  if (x < 0.0) {
    r = -r;
  }
  return r;
}

constexpr std::array<double, 6> kSinCoeff = {
    from_bits(0x3de5d8fd1fd19ccdULL), from_bits(0xbe5ae5e5a9291f5dULL),
    from_bits(0x3ec71de3567d48a1ULL), from_bits(0xbf2a01a019bfdf03ULL),
    from_bits(0x3f8111111110f7d0ULL), from_bits(0xbfc5555555555548ULL),
};

constexpr std::array<double, 6> kCosCoeff = {
    from_bits(0xbda8fa49a0861a9bULL), from_bits(0x3e21ee9d7b4e3f05ULL),
    from_bits(0xbe927e4f7eac4bc6ULL), from_bits(0x3efa01a019c844f5ULL),
    from_bits(0xbf56c16c16c14f91ULL), from_bits(0x3fa555555555554bULL),
};

constexpr double kPi4A = from_bits(0x3fe921fb40000000ULL);
constexpr double kPi4B = from_bits(0x3e64442d00000000ULL);
constexpr double kPi4C = from_bits(0x3ce8469898cc5170ULL);
constexpr double kFourOverPi = from_bits(0x3ff45f306dc9c883ULL);

// Callers come solely from sin_pi, which reduces |x| to at most pi, so large-argument
// Payne-Hanek reduction is unreachable here.
double go_cos(double x) noexcept {
  if (std::isnan(x) || std::isinf(x)) {
    return kGoNaN;
  }
  bool sign = false;
  x = std::fabs(x);

  std::uint64_t j = static_cast<std::uint64_t>(x * kFourOverPi);
  auto y = static_cast<double>(j);
  if ((j & 1U) == 1U) {
    j += 1U;
    y += 1.0;
  }
  j &= 7U;
  const double z = ((x - y * kPi4A) - y * kPi4B) - y * kPi4C;

  if (j > 3U) {
    j -= 4U;
    sign = !sign;
  }
  if (j > 1U) {
    sign = !sign;
  }

  const double zz = z * z;
  if (j == 1U || j == 2U) {
    y = z + z * zz *
                ((((((kSinCoeff[0] * zz) + kSinCoeff[1]) * zz + kSinCoeff[2]) * zz + kSinCoeff[3]) *
                      zz +
                  kSinCoeff[4]) *
                     zz +
                 kSinCoeff[5]);
  } else {
    y = 1.0 - 0.5 * zz +
        zz * zz *
            ((((((kCosCoeff[0] * zz) + kCosCoeff[1]) * zz + kCosCoeff[2]) * zz + kCosCoeff[3]) *
                  zz +
              kCosCoeff[4]) *
                 zz +
             kCosCoeff[5]);
  }
  return sign ? -y : y;
}

double go_sin(double x) noexcept {
  if (x == 0.0 || std::isnan(x)) {
    return x;
  }
  if (std::isinf(x)) {
    return kGoNaN;
  }
  bool sign = false;
  if (x < 0.0) {
    x = -x;
    sign = true;
  }

  std::uint64_t j = static_cast<std::uint64_t>(x * kFourOverPi);
  auto y = static_cast<double>(j);
  if ((j & 1U) == 1U) {
    j += 1U;
    y += 1.0;
  }
  j &= 7U;
  const double z = ((x - y * kPi4A) - y * kPi4B) - y * kPi4C;

  if (j > 3U) {
    sign = !sign;
    j -= 4U;
  }

  const double zz = z * z;
  if (j == 1U || j == 2U) {
    y = 1.0 - 0.5 * zz +
        zz * zz *
            ((((((kCosCoeff[0] * zz) + kCosCoeff[1]) * zz + kCosCoeff[2]) * zz + kCosCoeff[3]) *
                  zz +
              kCosCoeff[4]) *
                 zz +
             kCosCoeff[5]);
  } else {
    y = z + z * zz *
                ((((((kSinCoeff[0] * zz) + kSinCoeff[1]) * zz + kSinCoeff[2]) * zz + kSinCoeff[3]) *
                      zz +
                  kSinCoeff[4]) *
                     zz +
                 kSinCoeff[5]);
  }
  return sign ? -y : y;
}

double sin_pi(double x) noexcept {
  if (x < 0.25) {
    return -go_sin(kPi * x);
  }
  double z = std::floor(x);
  int n = 0;
  if (z != x) {
    x = go_mod(x, 2.0);
    n = static_cast<int>(x * 4.0);
  } else {
    if (x >= kTwoTo53) {
      x = 0.0;
      n = 0;
    } else {
      if (x < kTwoTo52) {
        z = x + kTwoTo52;
      }
      n = static_cast<int>(1ULL & std::bit_cast<std::uint64_t>(z));
      x = static_cast<double>(n);
      n <<= 2;
    }
  }
  switch (n) {
    case 0:
      x = go_sin(kPi * x);
      break;
    case 1:
    case 2:
      x = go_cos(kPi * (0.5 - x));
      break;
    case 3:
    case 4:
      x = go_sin(kPi * (1.0 - x));
      break;
    case 5:
    case 6:
      x = -go_cos(kPi * (x - 1.5));
      break;
    default:
      x = go_sin(kPi * (x - 2.0));
      break;
  }
  return -x;
}

constexpr std::array<double, 12> kLgamA = {
    from_bits(0x3fb3c467e37db0c8ULL), from_bits(0x3fd4a34cc4a60fadULL),
    from_bits(0x3fb13e001a5562a7ULL), from_bits(0x3f951322ac92547bULL),
    from_bits(0x3f7e404fb68fefe8ULL), from_bits(0x3f67add8ccb7926bULL),
    from_bits(0x3f538a94116f3f5dULL), from_bits(0x3f40b6c689b99c00ULL),
    from_bits(0x3f2cf2eced10e54dULL), from_bits(0x3f1c5088987dfb07ULL),
    from_bits(0x3efa7074428cfa52ULL), from_bits(0x3f07858e90a45837ULL),
};

constexpr std::array<double, 7> kLgamR = {
    1.0,
    from_bits(0x3ff645a762c4ab74ULL),
    from_bits(0x3fe71a1893d3dcdcULL),
    from_bits(0x3fc601edccfbdf27ULL),
    from_bits(0x3f9317ea742ed475ULL),
    from_bits(0x3f497ddaca41a95bULL),
    from_bits(0x3edebaf7a5b38140ULL),
};

constexpr std::array<double, 7> kLgamS = {
    from_bits(0xbfb3c467e37db0c8ULL), from_bits(0x3fcb848b36e20878ULL),
    from_bits(0x3fd4d98f4f139f59ULL), from_bits(0x3fc2bb9cbee5f2f7ULL),
    from_bits(0x3f9b481c7e939961ULL), from_bits(0x3f5e26b67368f239ULL),
    from_bits(0x3f00bfecdd17e945ULL),
};

constexpr std::array<double, 15> kLgamT = {
    from_bits(0x3fdef72bc8ee38a2ULL), from_bits(0xbfc2e4278dc6c509ULL),
    from_bits(0x3fb08b4294d5419bULL), from_bits(0xbfa0c9a8df35b713ULL),
    from_bits(0x3f9266e7970af9ecULL), from_bits(0xbf851f9fba91ec6aULL),
    from_bits(0x3f78fce0e370e344ULL), from_bits(0xbf6e2effb3e914d7ULL),
    from_bits(0x3f6282d32e15c915ULL), from_bits(0xbf56fe8ebf2d1af1ULL),
    from_bits(0x3f4cdf0cef61a8e9ULL), from_bits(0xbf41a6109c73e0ecULL),
    from_bits(0x3f34af6d6c0ebbf7ULL), from_bits(0xbf347f24ecc38c38ULL),
    from_bits(0x3f35fd3ee8c2d3f4ULL),
};

constexpr std::array<double, 6> kLgamU = {
    from_bits(0xbfb3c467e37db0c8ULL), from_bits(0x3fe4401e8b005dffULL),
    from_bits(0x3ff7475cd119bd6fULL), from_bits(0x3fef497644ea8450ULL),
    from_bits(0x3fcd4eaef6010924ULL), from_bits(0x3f8b678bbf2bab09ULL),
};

constexpr std::array<double, 6> kLgamV = {
    1.0,
    from_bits(0x4003a5d7c2bd619cULL),
    from_bits(0x40010725a42b18f5ULL),
    from_bits(0x3fe89dfbe45050afULL),
    from_bits(0x3fBAAE55D6537C88ULL),
    from_bits(0x3f6a5abb57d0cf61ULL),
};

constexpr std::array<double, 7> kLgamW = {
    from_bits(0x3fdacfe390c97d69ULL), from_bits(0x3fb555555555553bULL),
    from_bits(0xbf66c16c16b02e5cULL), from_bits(0x3f4a019f98cf38b6ULL),
    from_bits(0xbf4380cb8c0fe741ULL), from_bits(0x3f4b67ba4cdad5d1ULL),
    from_bits(0xbf5ab89d0b9e43e4ULL),
};

}  // namespace

// Reduce 1+x to 2^k*(1+f), retaining the rounding error of the addition.
// Go's log1p uses a nested polynomial, unlike the split polynomial in go_log.
double go_log1p(double x) noexcept {
  if (x < -1 || std::isnan(x)) {
    return kGoNaN;
  }
  if (x == -1) {
    return -std::numeric_limits<double>::infinity();
  }
  if (std::isinf(x)) {
    return x;
  }
  if (std::abs(x) < 0x1p-29) {
    return std::abs(x) < 0x1p-54 ? x : x - x * x * .5;
  }
  double f = x, correction = 0;
  int k = 0;
  bool tiny = false;
  if (x <= -0.2928932188134524755992 || x >= 0.4142135623730950488017) {
    double u = x < kTwoTo53 ? 1 + x : x;
    auto bits = std::bit_cast<std::uint64_t>(u);
    k = static_cast<int>(bits >> kShift) - kBias;
    if (x < kTwoTo53) {
      correction = (k > 0 ? 1 - (u - x) : x - (u - 1)) / u;
    }
    auto mantissa = bits & 0x000fffffffffffffULL;
    if (mantissa < 0x0006a09e667f3bcdULL) {
      f = from_bits(mantissa | 0x3ff0000000000000ULL) - 1;
      tiny = mantissa == 0;
    } else {
      ++k;
      f = from_bits(mantissa | 0x3fe0000000000000ULL) - 1;
      tiny = mantissa > 0x000ffffffffffffcULL;
    }
  }
  const double half = .5 * f * f;
  const double tail = k * kLogLn2Lo + correction;
  if (tiny) {
    if (f == 0) {
      return k * kLogLn2Hi + tail;
    }
    const double r = half * (1 - (2.0 / 3) * f);
    return k == 0 ? f - r : k * kLogLn2Hi - ((r - tail) - f);
  }
  const double s = f / (2 + f);
  const double z = s * s;
  const double r = z * (kL1 + z * (kL2 + z * (kL3 + z * (kL4 + z * (kL5 + z * (kL6 + z * kL7))))));
  if (k == 0) {
    return f - (half - s * (half + r));
  }
  return k * kLogLn2Hi - ((half - (s * (half + r) + tail)) - f);
}

// Mirrors Go's math/log_amd64.s, including treating subnormal exponents directly as biased 0
// without normalizing first, so results match Go on linux/amd64 bit for bit.
double go_log(double x) noexcept {
  constexpr double kHSqrt2 = from_bits(0x3fe6a09e667f3bcdULL);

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

  double f1 = from_bits((bits & 0x000fffffffffffffULL) | 0x3fe0000000000000ULL);
  auto k = static_cast<double>(static_cast<std::int32_t>((bits >> 52) & 0x7ffULL) - 0x3fe);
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
double go_exp(double x) noexcept {
  constexpr double kLog2e = from_bits(0x3ff71547652b82feULL);
  constexpr double kLn2u = from_bits(0x3fe62e42fefa3000ULL);
  constexpr double kLn2l = from_bits(0x3d53de6af278ece6ULL);
  constexpr double kExpOverflow = from_bits(0x40862e42fefa39efULL);
  constexpr double kC0 = from_bits(0x3fe0000000000000ULL);
  constexpr double kC1 = from_bits(0x3ff0000000000000ULL);
  constexpr double kC2 = from_bits(0x4000000000000000ULL);
  constexpr double kC3 = from_bits(0x3fc5555555555555ULL);
  constexpr double kC4 = from_bits(0x3fa5555555555555ULL);
  constexpr double kC5 = from_bits(0x3f81111111111111ULL);
  constexpr double kC6 = from_bits(0x3f56c16c16c16c17ULL);
  constexpr double kC7 = from_bits(0x3f2a01a01a01a01aULL);
  constexpr double kC8 = from_bits(0x3efa01a01a01a01aULL);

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
    const double scale1 = from_bits(static_cast<std::uint64_t>(biased + 0x3FE) << 52);
    r *= scale1;
    biased = 1;
  } else if (biased >= 0x7FF) {
    return std::numeric_limits<double>::infinity();
  }
  const double scale2 = from_bits(static_cast<std::uint64_t>(biased) << 52);
  return r * scale2;
}

LgammaResult go_lgamma(double x) noexcept {
  // Exact float64 values of Go's arbitrary-precision constant expressions in math/lgamma.go.
  constexpr double kYminMinus1Plus027 = from_bits(0x3fe76987d0eaed22ULL);
  constexpr double kYminMinus1Minus027 = from_bits(0x3fc88766f1c02f69ULL);
  constexpr double kYminPlus027 = from_bits(0x3ffbb4c3e8757691ULL);
  constexpr double kYminMinus027 = from_bits(0x3ff310ecde3805edULL);
  constexpr double kTiny = from_bits(0x3b90000000000000ULL);
  constexpr double kTc = from_bits(0x3ff762d86356be3fULL);
  constexpr double kTcMinus1 = from_bits(0x3fdd8b618d5af8fcULL);
  constexpr double kTf = from_bits(0xbfbf19b9bcc38a42ULL);
  constexpr double kTt = from_bits(0xbc50c7caa48a971fULL);

  int sign = 1;
  if (std::isnan(x) || std::isinf(x)) {
    return {.lgamma = x, .sign = sign};
  }
  if (x == 0.0) {
    return {.lgamma = std::numeric_limits<double>::infinity(), .sign = sign};
  }

  bool neg = false;
  if (x < 0.0) {
    x = -x;
    neg = true;
  }

  if (x < kTiny) {
    if (neg) {
      sign = -1;
    }
    return {.lgamma = -go_log(x), .sign = sign};
  }

  double nadj = 0.0;
  if (neg) {
    if (x >= kTwoTo52) {
      return {.lgamma = std::numeric_limits<double>::infinity(), .sign = sign};
    }
    const double t = sin_pi(x);
    if (t == 0.0) {
      return {.lgamma = std::numeric_limits<double>::infinity(), .sign = sign};
    }
    nadj = go_log(kPi / std::fabs(t * x));
    if (t < 0.0) {
      sign = -1;
    }
  }

  double lgamma = 0.0;
  if (x == 1.0 || x == 2.0) {
    return {.lgamma = 0.0, .sign = sign};
  }
  if (x < 2.0) {
    double y = 0.0;
    int branch = 0;
    if (x <= 0.9) {
      lgamma = -go_log(x);
      if (x >= kYminMinus1Plus027) {
        y = 1.0 - x;
        branch = 0;
      } else if (x >= kYminMinus1Minus027) {
        y = x - kTcMinus1;
        branch = 1;
      } else {
        y = x;
        branch = 2;
      }
    } else {
      lgamma = 0.0;
      if (x >= kYminPlus027) {
        y = 2.0 - x;
        branch = 0;
      } else if (x >= kYminMinus027) {
        y = x - kTc;
        branch = 1;
      } else {
        y = x - 1.0;
        branch = 2;
      }
    }
    if (branch == 0) {
      const double z = y * y;
      const double p1 =
          kLgamA[0] +
          z * (kLgamA[2] + z * (kLgamA[4] + z * (kLgamA[6] + z * (kLgamA[8] + z * kLgamA[10]))));
      const double p2 =
          z *
          (kLgamA[1] +
           z * (kLgamA[3] + z * (kLgamA[5] + z * (kLgamA[7] + z * (kLgamA[9] + z * kLgamA[11])))));
      const double p = y * p1 + p2;
      lgamma += (p - 0.5 * y);
    } else if (branch == 1) {
      const double z = y * y;
      const double w = z * y;
      const double p1 =
          kLgamT[0] + w * (kLgamT[3] + w * (kLgamT[6] + w * (kLgamT[9] + w * kLgamT[12])));
      const double p2 =
          kLgamT[1] + w * (kLgamT[4] + w * (kLgamT[7] + w * (kLgamT[10] + w * kLgamT[13])));
      const double p3 =
          kLgamT[2] + w * (kLgamT[5] + w * (kLgamT[8] + w * (kLgamT[11] + w * kLgamT[14])));
      const double p = z * p1 - (kTt - w * (p2 + y * p3));
      lgamma += (kTf + p);
    } else {
      const double p1 =
          y *
          (kLgamU[0] +
           y * (kLgamU[1] + y * (kLgamU[2] + y * (kLgamU[3] + y * (kLgamU[4] + y * kLgamU[5])))));
      const double p2 =
          1.0 +
          y * (kLgamV[1] + y * (kLgamV[2] + y * (kLgamV[3] + y * (kLgamV[4] + y * kLgamV[5]))));
      lgamma += (-0.5 * y + p1 / p2);
    }
  } else if (x < 8.0) {
    const auto i = static_cast<int>(x);
    const double y = x - static_cast<double>(i);
    const double p =
        y * (kLgamS[0] +
             y * (kLgamS[1] +
                  y * (kLgamS[2] +
                       y * (kLgamS[3] + y * (kLgamS[4] + y * (kLgamS[5] + y * kLgamS[6]))))));
    const double q =
        1.0 +
        y * (kLgamR[1] +
             y * (kLgamR[2] + y * (kLgamR[3] + y * (kLgamR[4] + y * (kLgamR[5] + y * kLgamR[6])))));
    lgamma = 0.5 * y + p / q;
    double z = 1.0;
    if (i >= 7) {
      z *= (y + 6.0);
    }
    if (i >= 6) {
      z *= (y + 5.0);
    }
    if (i >= 5) {
      z *= (y + 4.0);
    }
    if (i >= 4) {
      z *= (y + 3.0);
    }
    if (i >= 3) {
      z *= (y + 2.0);
      lgamma += go_log(z);
    }
  } else if (x < kTwoTo58) {
    const double t = go_log(x);
    const double z = 1.0 / x;
    const double y = z * z;
    const double w =
        kLgamW[0] +
        z * (kLgamW[1] +
             y * (kLgamW[2] + y * (kLgamW[3] + y * (kLgamW[4] + y * (kLgamW[5] + y * kLgamW[6])))));
    lgamma = (x - 0.5) * (t - 1.0) + w;
  } else {
    lgamma = x * (go_log(x) - 1.0);
  }

  if (neg) {
    lgamma = nadj - lgamma;
  }
  return {.lgamma = lgamma, .sign = sign};
}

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
    a1 = go_exp(yf * go_log(x));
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
