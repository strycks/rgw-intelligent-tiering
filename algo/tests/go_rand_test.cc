// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/algo/go_rand.h"

#include <gtest/gtest.h>

#include <bit>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <ios>
#include <sstream>
#include <stdexcept>
#include <string>

namespace tiering::algo {
namespace {

TEST(GoRand, MatchesGoPcgGoldenVectorsBitForBit) {
  const std::string path = std::string(TIERING_ALGO_FIXTURE_DIR) + "/go_rand_golden.txt";
  std::ifstream in(path);
  ASSERT_TRUE(in.is_open()) << "failed to open fixture: " << path;

  std::size_t records = 0;
  std::string line;
  while (std::getline(in, line)) {
    if (line.empty() || line[0] == '#') {
      continue;
    }
    std::istringstream ss(line);
    char kind = 0;
    std::uint64_t s1 = 0;
    std::uint64_t s2 = 0;
    ASSERT_TRUE(ss >> kind >> std::hex >> s1 >> s2 >> std::dec) << line;
    GoRand rng(s1, s2);

    if (kind == 'U') {
      std::size_t count = 0;
      ASSERT_TRUE(ss >> count) << line;
      for (std::size_t i = 0; i < count; ++i) {
        std::uint64_t expected = 0;
        ASSERT_TRUE(ss >> std::hex >> expected) << line;
        EXPECT_EQ(rng.next_uint64(), expected) << "U mismatch at " << i << ": " << line;
      }
    } else if (kind == 'F') {
      std::size_t count = 0;
      ASSERT_TRUE(ss >> count) << line;
      for (std::size_t i = 0; i < count; ++i) {
        std::uint64_t expected = 0;
        ASSERT_TRUE(ss >> std::hex >> expected) << line;
        EXPECT_EQ(std::bit_cast<std::uint64_t>(rng.float64()), expected)
            << "F mismatch at " << i << ": " << line;
      }
    } else if (kind == 'N') {
      std::size_t count = 0;
      ASSERT_TRUE(ss >> count) << line;
      for (std::size_t i = 0; i < count; ++i) {
        std::uint64_t expected = 0;
        ASSERT_TRUE(ss >> std::hex >> expected) << line;
        EXPECT_EQ(std::bit_cast<std::uint64_t>(rng.norm_float64()), expected)
            << "N mismatch at " << i << ": " << line;
      }
    } else if (kind == 'T') {
      std::uint64_t expected_norm = 0;
      std::uint64_t expected_next = 0;
      ASSERT_TRUE(ss >> std::hex >> expected_norm >> expected_next) << line;
      EXPECT_EQ(std::bit_cast<std::uint64_t>(rng.norm_float64()), expected_norm)
          << "T norm mismatch: " << line;
      EXPECT_EQ(rng.next_uint64(), expected_next) << "T stream position mismatch: " << line;
    } else if (kind == 'I') {
      std::int64_t n = 0;
      std::size_t count = 0;
      ASSERT_TRUE(ss >> n >> count) << line;
      GoRand rng_int(s1, s2);
      for (std::size_t i = 0; i < count; ++i) {
        std::int64_t expected = 0;
        ASSERT_TRUE(ss >> expected) << line;
        EXPECT_EQ(rng.int64_n(n), expected) << "I int64_n mismatch at " << i << ": " << line;
        EXPECT_EQ(rng_int.int_n(n), expected) << "I int_n mismatch at " << i << ": " << line;
      }
    } else if (kind == 'P') {
      std::int64_t n = 0;
      ASSERT_TRUE(ss >> n) << line;
      const auto got = rng.perm(n);
      ASSERT_EQ(got.size(), static_cast<std::size_t>(n));
      for (std::size_t i = 0; i < got.size(); ++i) {
        std::int64_t expected = 0;
        ASSERT_TRUE(ss >> expected) << line;
        EXPECT_EQ(got[i], expected) << "P mismatch at " << i << ": " << line;
      }
    } else {
      FAIL() << "unexpected fixture record kind: " << kind;
    }
    ++records;
  }
  EXPECT_GT(records, 0U);
}

TEST(GoRand, RejectsInvalidBounds) {
  GoRand rng(1, 2);
  EXPECT_THROW(rng.uint64_n(0), std::invalid_argument);
  EXPECT_THROW(rng.int64_n(0), std::invalid_argument);
  EXPECT_THROW(rng.int64_n(-5), std::invalid_argument);
  EXPECT_THROW(rng.int_n(0), std::invalid_argument);
  EXPECT_THROW(rng.perm(-1), std::invalid_argument);
}

TEST(GoRand, SeedResetsStream) {
  GoRand rng(42, 99);
  const std::uint64_t first = rng.next_uint64();
  (void)rng.next_uint64();
  rng.seed(42, 99);
  EXPECT_EQ(rng.next_uint64(), first);
}

}  // namespace
}  // namespace tiering::algo
