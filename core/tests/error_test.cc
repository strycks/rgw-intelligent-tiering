// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/error.h"

#include <gtest/gtest.h>

#include <cerrno>

namespace tiering {
namespace {

TEST(Error, FailKeepsKindCodeAndMessage) {
  const Result<int> result = fail(ErrorKind::kTransient, "read timed out", ETIMEDOUT);

  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().kind, ErrorKind::kTransient);
  EXPECT_EQ(result.error().code, ETIMEDOUT);
  EXPECT_EQ(result.error().message, "read timed out");
}

}  // namespace
}  // namespace tiering
