// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/ewma.h"

#include <gtest/gtest.h>

#include <cerrno>
#include <limits>

#include "test_helpers.h"

namespace tiering {
namespace {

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
