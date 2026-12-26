// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/text.h"

#include <gtest/gtest.h>

#include <string_view>

namespace tiering {
namespace {

TEST(Text, TrimSpaceMatchesGoUnicodeWhiteSpace) {
  EXPECT_EQ(trim_space(""), "");
  EXPECT_EQ(trim_space(" \t\n\r\v\f"), "");
  EXPECT_EQ(trim_space("\u0085\u00a0\u1680\u2000\u200a\u2028\u2029\u202f\u205f\u3000"), "");
  EXPECT_EQ(trim_space("\u00a0hello\u3000"), "hello");
  EXPECT_EQ(trim_space(" \n\t a b \r\u2003"), "a b");
  EXPECT_TRUE(is_blank("\u00a0"));
  EXPECT_TRUE(is_blank("\u3000"));
  EXPECT_TRUE(is_blank("\n"));
  EXPECT_FALSE(is_blank("\u00a0x\u3000"));
}

}  // namespace
}  // namespace tiering
