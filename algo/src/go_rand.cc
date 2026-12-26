// SPDX-License-Identifier: LGPL-2.1-or-later
// Adapted from Go's standard library (go1.26.6, linux/amd64):
//   - src/math/rand/v2/pcg.go
//   - src/math/rand/v2/rand.go
//   - src/math/rand/v2/normal.go
//   - src/math/bits/bits.go (Mul64 and Add64)
// Copyright 2009, 2017, 2023 The Go Authors. All rights reserved.
#include "tiering/algo/go_rand.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <utility>
#include <vector>

#include "tiering/go_math.h"

namespace tiering::algo {
namespace {

struct Mul64Result {
  std::uint64_t hi;
  std::uint64_t lo;
};

constexpr Mul64Result mul64(std::uint64_t x, std::uint64_t y) noexcept {
  constexpr std::uint64_t kMask32 = 0xffffffffULL;
  const std::uint64_t x0 = x & kMask32;
  const std::uint64_t x1 = x >> 32;
  const std::uint64_t y0 = y & kMask32;
  const std::uint64_t y1 = y >> 32;
  const std::uint64_t w0 = x0 * y0;
  const std::uint64_t t = x1 * y0 + (w0 >> 32);
  std::uint64_t w1 = t & kMask32;
  const std::uint64_t w2 = t >> 32;
  w1 += x0 * y1;
  return {
      .hi = x1 * y1 + w2 + (w1 >> 32),
      .lo = x * y,
  };
}

struct Add64Result {
  std::uint64_t sum;
  std::uint64_t carry;
};

constexpr Add64Result add64(std::uint64_t x, std::uint64_t y, std::uint64_t carry) noexcept {
  const std::uint64_t sum = x + y + carry;
  const std::uint64_t carry_out = ((x & y) | ((x | y) & ~sum)) >> 63;
  return {.sum = sum, .carry = carry_out};
}

constexpr std::array<std::uint32_t, 128> kKn = {
    0x76ad2212, 0x0,        0x600f1b53, 0x6ce447a6, 0x725b46a2, 0x7560051d, 0x774921eb, 0x789a25bd,
    0x799045c3, 0x7a4bce5d, 0x7adf629f, 0x7b5682a6, 0x7bb8a8c6, 0x7c0ae722, 0x7c50cce7, 0x7c8cec5b,
    0x7cc12cd6, 0x7ceefed2, 0x7d177e0b, 0x7d3b8883, 0x7d5bce6c, 0x7d78dd64, 0x7d932886, 0x7dab0e57,
    0x7dc0dd30, 0x7dd4d688, 0x7de73185, 0x7df81cea, 0x7e07c0a3, 0x7e163efa, 0x7e23b587, 0x7e303dfd,
    0x7e3beec2, 0x7e46db77, 0x7e51155d, 0x7e5aabb3, 0x7e63abf7, 0x7e6c222c, 0x7e741906, 0x7e7b9a18,
    0x7e82adfa, 0x7e895c63, 0x7e8fac4b, 0x7e95a3fb, 0x7e9b4924, 0x7ea0a0ef, 0x7ea5b00d, 0x7eaa7ac3,
    0x7eaf04f3, 0x7eb3522a, 0x7eb765a5, 0x7ebb4259, 0x7ebeeafd, 0x7ec2620a, 0x7ec5a9c4, 0x7ec8c441,
    0x7ecbb365, 0x7ece78ed, 0x7ed11671, 0x7ed38d62, 0x7ed5df12, 0x7ed80cb4, 0x7eda175c, 0x7edc0005,
    0x7eddc78e, 0x7edf6ebf, 0x7ee0f647, 0x7ee25ebe, 0x7ee3a8a9, 0x7ee4d473, 0x7ee5e276, 0x7ee6d2f5,
    0x7ee7a620, 0x7ee85c10, 0x7ee8f4cd, 0x7ee97047, 0x7ee9ce59, 0x7eea0eca, 0x7eea3147, 0x7eea3568,
    0x7eea1aab, 0x7ee9e071, 0x7ee98602, 0x7ee90a88, 0x7ee86d08, 0x7ee7ac6a, 0x7ee6c769, 0x7ee5bc9c,
    0x7ee48a67, 0x7ee32efc, 0x7ee1a857, 0x7edff42f, 0x7ede0ffa, 0x7edbf8d9, 0x7ed9ab94, 0x7ed7248d,
    0x7ed45fae, 0x7ed1585c, 0x7ece095f, 0x7eca6ccb, 0x7ec67be2, 0x7ec22eee, 0x7ebd7d1a, 0x7eb85c35,
    0x7eb2c075, 0x7eac9c20, 0x7ea5df27, 0x7e9e769f, 0x7e964c16, 0x7e8d44ba, 0x7e834033, 0x7e781728,
    0x7e6b9933, 0x7e5d8a1a, 0x7e4d9ded, 0x7e3b737a, 0x7e268c2f, 0x7e0e3ff5, 0x7df1aa5d, 0x7dcf8c72,
    0x7da61a1e, 0x7d72a0fb, 0x7d30e097, 0x7cd9b4ab, 0x7c600f1a, 0x7ba90bdc, 0x7a722176, 0x77d664e5,
};

constexpr std::array<float, 128> kWn = {
    1.7290405e-09f, 1.2680929e-10f, 1.6897518e-10f, 1.9862688e-10f, 2.2232431e-10f, 2.4244937e-10f,
    2.601613e-10f,  2.7611988e-10f, 2.9073963e-10f, 3.042997e-10f,  3.1699796e-10f, 3.289802e-10f,
    3.4035738e-10f, 3.5121603e-10f, 3.616251e-10f,  3.7164058e-10f, 3.8130857e-10f, 3.9066758e-10f,
    3.9975012e-10f, 4.08584e-10f,   4.1719309e-10f, 4.2559822e-10f, 4.338176e-10f,  4.418672e-10f,
    4.497613e-10f,  4.5751258e-10f, 4.651324e-10f,  4.7263105e-10f, 4.8001775e-10f, 4.87301e-10f,
    4.944885e-10f,  5.015873e-10f,  5.0860405e-10f, 5.155446e-10f,  5.2241467e-10f, 5.2921934e-10f,
    5.359635e-10f,  5.426517e-10f,  5.4928817e-10f, 5.5587696e-10f, 5.624219e-10f,  5.6892646e-10f,
    5.753941e-10f,  5.818282e-10f,  5.882317e-10f,  5.946077e-10f,  6.00959e-10f,   6.072884e-10f,
    6.135985e-10f,  6.19892e-10f,   6.2617134e-10f, 6.3243905e-10f, 6.386974e-10f,  6.449488e-10f,
    6.511956e-10f,  6.5744005e-10f, 6.6368433e-10f, 6.699307e-10f,  6.7618144e-10f, 6.824387e-10f,
    6.8870465e-10f, 6.949815e-10f,  7.012715e-10f,  7.075768e-10f,  7.1389966e-10f, 7.202424e-10f,
    7.266073e-10f,  7.329966e-10f,  7.394128e-10f,  7.4585826e-10f, 7.5233547e-10f, 7.58847e-10f,
    7.653954e-10f,  7.719835e-10f,  7.7861395e-10f, 7.852897e-10f,  7.920138e-10f,  7.987892e-10f,
    8.0561924e-10f, 8.125073e-10f,  8.194569e-10f,  8.2647167e-10f, 8.3355556e-10f, 8.407127e-10f,
    8.479473e-10f,  8.55264e-10f,   8.6266755e-10f, 8.7016316e-10f, 8.777562e-10f,  8.8545243e-10f,
    8.932582e-10f,  9.0117996e-10f, 9.09225e-10f,   9.174008e-10f,  9.2571584e-10f, 9.341788e-10f,
    9.427997e-10f,  9.515889e-10f,  9.605579e-10f,  9.697193e-10f,  9.790869e-10f,  9.88676e-10f,
    9.985036e-10f,  1.0085882e-09f, 1.0189509e-09f, 1.0296151e-09f, 1.0406069e-09f, 1.0519566e-09f,
    1.063698e-09f,  1.0758702e-09f, 1.0885183e-09f, 1.1016947e-09f, 1.1154611e-09f, 1.1298902e-09f,
    1.1450696e-09f, 1.1611052e-09f, 1.1781276e-09f, 1.1962995e-09f, 1.2158287e-09f, 1.2369856e-09f,
    1.2601323e-09f, 1.2857697e-09f, 1.3146202e-09f, 1.347784e-09f,  1.3870636e-09f, 1.4357403e-09f,
    1.5008659e-09f, 1.6030948e-09f,
};

constexpr std::array<float, 128> kFn = {
    1.0f,         0.9635997f,    0.9362827f,   0.9130436f,   0.89228165f,  0.87324303f,
    0.8555006f,   0.8387836f,    0.8229072f,   0.8077383f,   0.793177f,    0.7791461f,
    0.7655842f,   0.7524416f,    0.73967725f,  0.7272569f,   0.7151515f,   0.7033361f,
    0.69178915f,  0.68049186f,   0.6694277f,   0.658582f,    0.6479418f,   0.63749546f,
    0.6272325f,   0.6171434f,    0.6072195f,   0.5974532f,   0.58783704f,  0.5783647f,
    0.56903f,     0.5598274f,    0.5507518f,   0.54179835f,  0.5329627f,   0.52424055f,
    0.5156282f,   0.50712204f,   0.49871865f,  0.49041483f,  0.48220766f,  0.4740943f,
    0.46607214f,  0.4581387f,    0.45029163f,  0.44252872f,  0.43484783f,  0.427247f,
    0.41972435f,  0.41227803f,   0.40490642f,  0.39760786f,  0.3903808f,   0.3832238f,
    0.37613547f,  0.36911446f,   0.3621595f,   0.35526937f,  0.34844297f,  0.34167916f,
    0.33497685f,  0.3283351f,    0.3217529f,   0.3152294f,   0.30876362f,  0.30235484f,
    0.29600215f,  0.28970486f,   0.2834622f,   0.2772735f,   0.27113807f,  0.2650553f,
    0.25902456f,  0.2530453f,    0.24711695f,  0.241239f,    0.23541094f,  0.22963232f,
    0.2239027f,   0.21822165f,   0.21258877f,  0.20700371f,  0.20146611f,  0.19597565f,
    0.19053204f,  0.18513499f,   0.17978427f,  0.17447963f,  0.1692209f,   0.16400786f,
    0.15884037f,  0.15371831f,   0.14864157f,  0.14361008f,  0.13862377f,  0.13368265f,
    0.12878671f,  0.12393598f,   0.119130544f, 0.11437051f,  0.10965602f,  0.104987256f,
    0.10036444f,  0.095787846f,  0.0912578f,   0.08677467f,  0.0823389f,   0.077950984f,
    0.073611505f, 0.06932112f,   0.06508058f,  0.06089077f,  0.056752663f, 0.0526674f,
    0.048636295f, 0.044660863f,  0.040742867f, 0.03688439f,  0.033087887f, 0.029356318f,
    0.025693292f, 0.022103304f,  0.018592102f, 0.015167298f, 0.011839478f, 0.008624485f,
    0.005548995f, 0.0026696292f,
};

}  // namespace

std::uint64_t GoRand::next_uint64() noexcept {
  constexpr std::uint64_t kMulHi = 2549297995355413924ULL;
  constexpr std::uint64_t kMulLo = 4865540595714422341ULL;
  constexpr std::uint64_t kIncHi = 6364136223846793005ULL;
  constexpr std::uint64_t kIncLo = 1442695040888963407ULL;
  constexpr std::uint64_t kCheapMul = 0xda942042e4dd58b5ULL;

  const auto [mhi, mlo] = mul64(lo_, kMulLo);
  std::uint64_t hi = mhi + hi_ * kMulLo + lo_ * kMulHi;
  const auto [lo, c] = add64(mlo, kIncLo, 0);
  hi = add64(hi, kIncHi, c).sum;
  lo_ = lo;
  hi_ = hi;

  // DXSM output mixing.
  hi ^= hi >> 32;
  hi *= kCheapMul;
  hi ^= hi >> 48;
  hi *= (lo | 1ULL);
  return hi;
}

std::uint64_t GoRand::uint64_n(std::uint64_t n) {
  if (n == 0) {
    throw std::invalid_argument("invalid argument to uint64_n");
  }
  if ((n & (n - 1)) == 0) {
    return next_uint64() & (n - 1);
  }
  // Lemire's unbiased multiply-high reduction, matching Go's math/rand/v2.uint64n.
  auto prod = mul64(next_uint64(), n);
  if (prod.lo < n) {
    const std::uint64_t thresh = (0ULL - n) % n;
    while (prod.lo < thresh) {
      prod = mul64(next_uint64(), n);
    }
  }
  return prod.hi;
}

std::int64_t GoRand::int64_n(std::int64_t n) {
  if (n <= 0) {
    throw std::invalid_argument("invalid argument to int64_n");
  }
  return static_cast<std::int64_t>(uint64_n(static_cast<std::uint64_t>(n)));
}

double GoRand::float64() noexcept {
  constexpr double kScale = static_cast<double>(std::uint64_t{1} << 53);
  return static_cast<double>((next_uint64() << 11) >> 11) / kScale;
}

double GoRand::norm_float64() noexcept {
  constexpr double kRn = 3.442619855899;
  for (;;) {
    const std::uint64_t u = next_uint64();
    const auto j = static_cast<std::int32_t>(u);
    const auto i = static_cast<std::size_t>((u >> 32) & 0x7fULL);
    const double x = static_cast<double>(j) * static_cast<double>(kWn[i]);
    const std::uint32_t abs_j =
        j < 0 ? (0U - static_cast<std::uint32_t>(j)) : static_cast<std::uint32_t>(j);
    if (abs_j < kKn[i]) {
      return x;
    }
    if (i == 0) {
      double tx = 0.0;
      for (;;) {
        tx = -go_log(float64()) * (1.0 / kRn);
        const double ty = -go_log(float64());
        if (ty + ty >= tx * tx) {
          break;
        }
      }
      return j > 0 ? (kRn + tx) : (-kRn - tx);
    }
    if (kFn[i] + static_cast<float>(float64()) * (kFn[i - 1] - kFn[i]) <
        static_cast<float>(go_exp(-0.5 * x * x))) {
      return x;
    }
  }
}

std::vector<std::int64_t> GoRand::perm(std::int64_t n) {
  if (n < 0) {
    throw std::invalid_argument("invalid argument to perm");
  }
  std::vector<std::int64_t> p(static_cast<std::size_t>(n));
  for (std::int64_t i = 0; i < n; ++i) {
    p[static_cast<std::size_t>(i)] = i;
  }
  shuffle(n, [&](std::int64_t i, std::int64_t j) {
    std::swap(p[static_cast<std::size_t>(i)], p[static_cast<std::size_t>(j)]);
  });
  return p;
}

}  // namespace tiering::algo
