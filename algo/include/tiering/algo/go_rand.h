// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <cstdint>
#include <stdexcept>
#include <vector>

namespace tiering::algo {

// Port of Go's math/rand/v2 PCG (DXSM) and Rand methods (go1.26.6, linux/amd64).
// Produces bit-for-bit identical sequences for the same (seed1, seed2).
class GoRand {
 public:
  GoRand(std::uint64_t seed1, std::uint64_t seed2) noexcept : hi_(seed1), lo_(seed2) {}

  void seed(std::uint64_t seed1, std::uint64_t seed2) noexcept {
    hi_ = seed1;
    lo_ = seed2;
  }

  std::uint64_t next_uint64() noexcept;

  std::int64_t next_int64() noexcept {
    return static_cast<std::int64_t>(next_uint64() & ~(std::uint64_t{1} << 63));
  }

  std::uint32_t next_uint32() noexcept { return static_cast<std::uint32_t>(next_uint64() >> 32); }

  std::int32_t next_int32() noexcept { return static_cast<std::int32_t>(next_uint64() >> 33); }

  // Returns a uniformly distributed value in [0, n). Throws std::invalid_argument if n == 0.
  std::uint64_t uint64_n(std::uint64_t n);

  // Returns a uniformly distributed value in [0, n). Throws std::invalid_argument if n <= 0.
  std::int64_t int64_n(std::int64_t n);

  std::int64_t int_n(std::int64_t n) { return int64_n(n); }

  // Returns a uniformly distributed double in [0.0, 1.0).
  double float64() noexcept;

  // Returns a standard normal sample (mean 0, stddev 1) using Go's Ziggurat algorithm.
  double norm_float64() noexcept;

  // Fisher-Yates shuffle matching Go's Rand.Shuffle. Throws std::invalid_argument if n < 0.
  template <typename SwapFn>
  void shuffle(std::int64_t n, SwapFn&& swap) {
    if (n < 0) {
      throw std::invalid_argument("invalid argument to shuffle");
    }
    for (std::int64_t i = n - 1; i > 0; --i) {
      const auto j = static_cast<std::int64_t>(uint64_n(static_cast<std::uint64_t>(i + 1)));
      swap(i, j);
    }
  }

  // Returns a pseudo-random permutation of [0, n). Throws std::invalid_argument if n < 0.
  std::vector<std::int64_t> perm(std::int64_t n);

 private:
  std::uint64_t hi_;
  std::uint64_t lo_;
};

}  // namespace tiering::algo
