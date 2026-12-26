// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/agent/schedule_oid.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <string>
#include <string_view>

#include "tiering/error.h"

namespace tiering::agent {
namespace {

TEST(ScheduleOid, ParsesValidNames) {
  {
    const auto parsed = parse_schedule_oid("5..a.b.c.0.7");
    ASSERT_TRUE(parsed) << parsed.error().message;
    EXPECT_EQ(parsed->raw, "5..a.b.c.0.7");
    EXPECT_EQ(parsed->day, 5);
    EXPECT_EQ(parsed->bucket.tenant, "");
    EXPECT_EQ(parsed->bucket.instance, "a.b.c");
    EXPECT_EQ(parsed->shard_version, 0U);
    EXPECT_EQ(parsed->shard, 7U);
  }
  {
    const auto parsed = parse_schedule_oid("5.t.b.0.7");
    ASSERT_TRUE(parsed) << parsed.error().message;
    EXPECT_EQ(parsed->raw, "5.t.b.0.7");
    EXPECT_EQ(parsed->day, 5);
    EXPECT_EQ(parsed->bucket.tenant, "t");
    EXPECT_EQ(parsed->bucket.instance, "b");
    EXPECT_EQ(parsed->shard_version, 0U);
    EXPECT_EQ(parsed->shard, 7U);
  }
  {
    const std::string oid = "0.tenant.a..b." +
                            std::to_string(std::numeric_limits<std::uint64_t>::max()) + "." +
                            std::to_string(std::numeric_limits<std::uint64_t>::max());
    const auto parsed = parse_schedule_oid(oid);
    ASSERT_TRUE(parsed) << parsed.error().message;
    EXPECT_EQ(parsed->day, 0);
    EXPECT_EQ(parsed->bucket.tenant, "tenant");
    EXPECT_EQ(parsed->bucket.instance, "a..b");
    EXPECT_EQ(parsed->shard_version, std::numeric_limits<std::uint64_t>::max());
    EXPECT_EQ(parsed->shard, std::numeric_limits<std::uint64_t>::max());
  }
}

TEST(ScheduleOid, RejectsInvalidNames) {
  constexpr std::string_view kCases[] = {
      "",
      "1.2.3",
      "1.2.3.4",
      "05.t.b.0.7",
      "5.t.b.-1.7",
      "5.t.b.0.-1",
      "5.t.b.00.7",
      "5.t.b.0.07",
      "5.t..0.7",
      "-1.t.b.0.7",
      "5.t.b.0.",
      "5.t.b..7",
      ".t.b.0.7",
      "9223372036854775808.t.b.0.7",
      "5.t.b.18446744073709551616.7",
      "5.t.b.0.18446744073709551616",
  };
  for (const auto oid : kCases) {
    const auto parsed = parse_schedule_oid(oid);
    ASSERT_FALSE(parsed) << "expected parse error for " << oid;
    EXPECT_EQ(parsed.error().kind, ErrorKind::kInvalid) << oid;
  }
}

}  // namespace
}  // namespace tiering::agent
