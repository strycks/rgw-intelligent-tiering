// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/go_pow.h"

#include <gtest/gtest.h>

#include <bit>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <ios>
#include <sstream>
#include <string>

#include "tiering/ewma.h"

namespace tiering {
namespace {

double from_bits(std::uint64_t bits) { return std::bit_cast<double>(bits); }

std::uint64_t to_bits(double value) { return std::bit_cast<std::uint64_t>(value); }

TEST(GoPow, MatchesCuratedGoGoldenVectorsBitForBit) {
  const std::string path = std::string(TIERING_CORE_FIXTURE_DIR) + "/go_pow_golden.txt";
  std::ifstream in(path);
  ASSERT_TRUE(in.is_open()) << "failed to open fixture: " << path;

  std::size_t ewma_count = 0;
  std::size_t pow_count = 0;
  std::string line;
  while (std::getline(in, line)) {
    if (line.empty() || line[0] == '#') {
      continue;
    }
    std::istringstream ss(line);
    char kind = 0;
    ASSERT_TRUE(ss >> kind) << line;

    if (kind == 'E') {
      std::uint64_t score_b = 0;
      std::int64_t delta = 0;
      std::int64_t days = 0;
      std::uint64_t alpha_b = 0;
      std::uint64_t decay_b = 0;
      std::uint64_t out_b = 0;
      ASSERT_TRUE(ss >> std::hex >> score_b >> std::dec >> delta >> days >> std::hex >> alpha_b >>
                  decay_b >> out_b)
          << line;

      const double score = from_bits(score_b);
      const double alpha = from_bits(alpha_b);
      const double got_decay = go_pow(1.0 - alpha, static_cast<double>(days));
      EXPECT_EQ(to_bits(got_decay), decay_b) << "decay mismatch on line: " << line;

      const auto got_score = ewma_update(score, delta, days, alpha);
      ASSERT_TRUE(got_score.has_value()) << "ewma_update failed on line: " << line;
      EXPECT_EQ(to_bits(*got_score), out_b) << "score mismatch on line: " << line;
      ++ewma_count;
    } else if (kind == 'P') {
      std::uint64_t x_b = 0;
      std::uint64_t y_b = 0;
      std::uint64_t expected_b = 0;
      ASSERT_TRUE(ss >> std::hex >> x_b >> y_b >> expected_b) << line;

      const double got = go_pow(from_bits(x_b), from_bits(y_b));
      EXPECT_EQ(to_bits(got), expected_b) << "pow mismatch on line: " << line;
      ++pow_count;
    } else {
      FAIL() << "unexpected fixture record kind: " << kind;
    }
  }

  EXPECT_GT(ewma_count, 0U);
  EXPECT_GT(pow_count, 0U);
}

}  // namespace
}  // namespace tiering
