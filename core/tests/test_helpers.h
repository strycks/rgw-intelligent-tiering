// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <gtest/gtest.h>

#include <string_view>

#include "tiering/error.h"

namespace tiering {

template <typename T>
void expect_invalid(const Result<T>& result, std::string_view context = {}) {
  ASSERT_FALSE(result.has_value()) << context;
  EXPECT_EQ(result.error().kind, ErrorKind::kInvalid) << context;
}

template <typename T>
void expect_invalid_code(const Result<T>& result, int code, std::string_view context = {}) {
  ASSERT_FALSE(result.has_value()) << context;
  EXPECT_EQ(result.error().kind, ErrorKind::kInvalid) << context;
  EXPECT_EQ(result.error().code, code) << context;
}

}  // namespace tiering
