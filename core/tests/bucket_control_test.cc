// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/bucket_control.h"

#include <gtest/gtest.h>

#include <map>
#include <optional>
#include <string>
#include <string_view>

#include "test_helpers.h"
#include "tiering/rados_names.h"

namespace tiering {
namespace {

std::map<std::string, std::string> base_fields(std::string_view status) {
  return {
      {"bucket_name", "test-bucket"},          {"shard_version", "0"},      {"num_shards", "64"},
      {"reshard_status", std::string(status)}, {"target_num_shards", "64"},
  };
}

TEST(BucketControl, ParsesAndFormatsDeletedDayByStatus) {
  // ACTIVE without deleted_day.
  const auto active = parse_bucket_control(base_fields(kControlStatusActive));
  ASSERT_TRUE(active.has_value());
  EXPECT_FALSE(active->deleted_day.has_value());
  const auto active_fields = format_bucket_control(*active);
  ASSERT_TRUE(active_fields.has_value());
  EXPECT_EQ(*active_fields, base_fields(kControlStatusActive));

  // DELETED with valid deleted_day.
  auto deleted_in = base_fields(kControlStatusDeleted);
  deleted_in["deleted_day"] = "20000";
  const auto deleted = parse_bucket_control(deleted_in);
  ASSERT_TRUE(deleted.has_value());
  EXPECT_EQ(deleted->deleted_day, 20000);
  const auto deleted_out = format_bucket_control(*deleted);
  ASSERT_TRUE(deleted_out.has_value());
  EXPECT_EQ(*deleted_out, deleted_in);

  // PURGED with valid deleted_day.
  auto purged_in = base_fields(kControlStatusPurged);
  purged_in["deleted_day"] = "5";
  const auto purged = parse_bucket_control(purged_in);
  ASSERT_TRUE(purged.has_value());
  EXPECT_EQ(purged->deleted_day, 5);
  EXPECT_EQ(format_bucket_control(*purged).value(), purged_in);

  // DELETED missing deleted_day.
  expect_invalid(parse_bucket_control(base_fields(kControlStatusDeleted)));

  // PURGED missing deleted_day.
  expect_invalid(parse_bucket_control(base_fields(kControlStatusPurged)));

  // DELETED with malformed deleted_day.
  for (const std::string_view bad : {"-1", "01", "x", ""}) {
    auto fields = base_fields(kControlStatusDeleted);
    fields["deleted_day"] = std::string(bad);
    expect_invalid(parse_bucket_control(fields), bad);
  }

  // ACTIVE or RESHARDING with unexpected deleted_day.
  for (const std::string_view status : {kControlStatusActive, kControlStatusResharding}) {
    auto fields = base_fields(status);
    fields["deleted_day"] = "3";
    expect_invalid(parse_bucket_control(fields), status);
  }
}

TEST(BucketControl, RejectsMissingKeysAndOutOfRangeShardCounts) {
  auto missing = base_fields(kControlStatusActive);
  missing.erase("num_shards");
  expect_invalid(parse_bucket_control(missing));

  auto zero_shards = base_fields(kControlStatusActive);
  zero_shards["num_shards"] = "0";
  expect_invalid(parse_bucket_control(zero_shards));

  auto too_many_shards = base_fields(kControlStatusActive);
  too_many_shards["target_num_shards"] = std::to_string(kMaxShardCount + 1);
  expect_invalid(parse_bucket_control(too_many_shards));

  const BucketControl max_ok{
      .bucket_name = "b",
      .shard_version = 18446744073709551615ULL,
      .num_shards = kMaxShardCount,
      .reshard_status = std::string(kControlStatusActive),
      .target_num_shards = kMaxShardCount,
      .deleted_day = std::nullopt,
  };
  const auto formatted = format_bucket_control(max_ok);
  ASSERT_TRUE(formatted.has_value());
  EXPECT_EQ(parse_bucket_control(*formatted).value(), max_ok);

  BucketControl bad = max_ok;
  bad.reshard_status = std::string(kControlStatusDeleted);
  expect_invalid(format_bucket_control(bad));

  bad.deleted_day = -1;
  expect_invalid(format_bucket_control(bad));

  bad = max_ok;
  bad.deleted_day = 1;
  expect_invalid(format_bucket_control(bad));

  bad = max_ok;
  bad.num_shards = 0;
  expect_invalid(format_bucket_control(bad));
}

}  // namespace
}  // namespace tiering
