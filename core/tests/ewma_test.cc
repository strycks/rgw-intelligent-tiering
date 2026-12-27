// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/ewma.h"

#include <gtest/gtest.h>

#include <bit>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <ios>
#include <limits>
#include <sstream>
#include <string>

#include "test_helpers.h"

namespace tiering {
namespace {

double from_bits(std::uint64_t bits) { return std::bit_cast<double>(bits); }

double relative_error(double got, double expected) {
  if (expected == 0.0) {
    return std::fabs(got);
  }
  return std::fabs(got - expected) / std::fabs(expected);
}

TEST(Ewma, ComputesExactGoldenScore) {
  const auto got = ewma_update(2.0, 5, 3, 0.5);
  ASSERT_TRUE(got.has_value());
  EXPECT_EQ(*got, 2.75);
}

TEST(Ewma, DecaysToZeroOverOneMillionDays) {
  const auto got = ewma_update(3.0, 0, 1000000, 0.5);
  ASSERT_TRUE(got.has_value());
  EXPECT_EQ(*got, 0.0);
}

TEST(Ewma, MatchesGoGoldenVectorsWithinGoPowError) {
  const std::string path = std::string(TIERING_CORE_FIXTURE_DIR) + "/go_pow_golden.txt";
  std::ifstream in(path);
  ASSERT_TRUE(in.is_open()) << "failed to open fixture: " << path;

  std::size_t ewma_count = 0;
  std::string line;
  while (std::getline(in, line)) {
    if (line.empty() || line[0] == '#') {
      continue;
    }
    std::istringstream ss(line);
    char kind = 0;
    ASSERT_TRUE(ss >> kind) << line;
    if (kind == 'P') {
      continue;
    }
    ASSERT_EQ(kind, 'E') << line;

    std::uint64_t score_b = 0;
    std::int64_t delta = 0;
    std::int64_t days = 0;
    std::uint64_t alpha_b = 0;
    std::uint64_t decay_b = 0;
    std::uint64_t out_b = 0;
    ASSERT_TRUE(ss >> std::hex >> score_b >> std::dec >> delta >> days >> std::hex >> alpha_b >>
                decay_b >> out_b)
        << line;

    // For days > 100000, Go's math.Pow drifts up to 3.89e-11 from exact (1 - alpha)^k on the
    // large-k stress rows in this fixture while std::pow matches exact arithmetic. Up to 100000
    // days the difference is below 1e-13.
    const double tol = (days > 100000) ? 5e-11 : 1e-13;
    const double score = from_bits(score_b);
    const double alpha = from_bits(alpha_b);
    const double got_decay = std::pow(1.0 - alpha, static_cast<double>(days));
    EXPECT_LE(relative_error(got_decay, from_bits(decay_b)), tol) << "decay mismatch: " << line;

    const auto got_score = ewma_update(score, delta, days, alpha);
    ASSERT_TRUE(got_score.has_value()) << "ewma_update failed on line: " << line;
    EXPECT_LE(relative_error(*got_score, from_bits(out_b)), tol) << "score mismatch: " << line;
    ++ewma_count;
  }

  EXPECT_EQ(ewma_count, 80U);
}

TEST(Ewma, RejectsInvalidParameters) {
  expect_invalid_code(ewma_update(2.0, 5, 0, 0.5), EINVAL, "k = 0");
  expect_invalid_code(ewma_update(2.0, -1, 1, 0.5), EINVAL, "delta < 0");
  expect_invalid_code(ewma_update(2.0, 5, 1, 0.0), EINVAL, "alpha = 0");
  expect_invalid_code(ewma_update(2.0, 5, 1, 1.0), EINVAL, "alpha = 1");
  expect_invalid_code(ewma_update(2.0, 5, 1, std::numeric_limits<double>::quiet_NaN()), EINVAL,
                      "alpha = NaN");
  expect_invalid_code(ewma_update(2.0, 5, 1, std::numeric_limits<double>::infinity()), EINVAL,
                      "alpha = +Inf");
  expect_invalid_code(ewma_update(-1.0, 5, 1, 0.5), EINVAL, "prev < 0");
  expect_invalid_code(ewma_update(std::numeric_limits<double>::quiet_NaN(), 5, 1, 0.5), EINVAL,
                      "prev = NaN");
  expect_invalid_code(ewma_update(std::numeric_limits<double>::infinity(), 5, 1, 0.5), EINVAL,
                      "prev = +Inf");
}

}  // namespace
}  // namespace tiering
