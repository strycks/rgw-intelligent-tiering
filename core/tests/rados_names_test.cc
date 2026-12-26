// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/rados_names.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <string>
#include <string_view>

#include "test_helpers.h"
#include "tiering/storage_key.h"

namespace tiering {
namespace {

TEST(RadosNames, MatchesGoldenDjb32HashesShardsAndOids) {
  constexpr int kWorkers = 4;
  constexpr std::uint64_t kNumShards = 65536;

  // Unversioned ASCII key.
  const auto k1 = build_storage_key("report", 'u', "");
  ASSERT_TRUE(k1.has_value());
  const std::uint32_t w_hash1 = djb32(worker_input("", "bucket-instance", *k1));
  const std::uint32_t obj_hash1 = djb32(*k1);
  EXPECT_EQ(w_hash1, 1241032349U);
  EXPECT_EQ(obj_hash1, 422451489U);
  EXPECT_EQ(worker_id(w_hash1, kWorkers), 1);
  EXPECT_EQ(object_shard_id(obj_hash1, kNumShards), 6433U);

  // Versioned ASCII key with raw 0xFF byte.
  const auto k2 = build_storage_key("report", 'v', "123");
  ASSERT_TRUE(k2.has_value());
  const std::uint32_t w_hash2 = djb32(worker_input("", "bucket-instance", *k2));
  const std::uint32_t obj_hash2 = djb32(*k2);
  EXPECT_EQ(w_hash2, 1300322514U);
  EXPECT_EQ(obj_hash2, 3346296150U);
  EXPECT_EQ(worker_id(w_hash2, kWorkers), 2);
  EXPECT_EQ(object_shard_id(obj_hash2, kNumShards), 27990U);

  EXPECT_EQ(control_oid("", "bucket-instance"), ".bucket-instance");
  EXPECT_EQ(state_oid("", "bucket-instance", 0, 27990), ".bucket-instance.0.27990");
  EXPECT_EQ(counter_oid("", "bucket-instance", 0, 12, 27990), ".bucket-instance.0.12.27990");
  const auto sched = schedule_oid(20717, "", "bucket-instance", 0, 27990);
  ASSERT_TRUE(sched.has_value());
  EXPECT_EQ(*sched, "20717..bucket-instance.0.27990");

  // Tenanted UTF-8 versioned key.
  const auto k3 = build_storage_key("tài-liệu", 'v', "V1");
  ASSERT_TRUE(k3.has_value());
  const std::uint32_t w_hash3 = djb32(worker_input("tenant1", "zone.123.4", *k3));
  const std::uint32_t obj_hash3 = djb32(*k3);
  EXPECT_EQ(w_hash3, 4251496254U);
  EXPECT_EQ(obj_hash3, 3444832101U);
  EXPECT_EQ(worker_id(w_hash3, kWorkers), 2);
  EXPECT_EQ(object_shard_id(obj_hash3, kNumShards), 63333U);

  EXPECT_EQ(control_oid("tenant1", "zone.123.4"), "tenant1.zone.123.4");
  EXPECT_EQ(state_oid("tenant1", "zone.123.4", 3, 63333), "tenant1.zone.123.4.3.63333");
  EXPECT_EQ(counter_oid("tenant1", "zone.123.4", 3, 7, 63333), "tenant1.zone.123.4.3.7.63333");
  const auto sched_t = schedule_oid(20717, "tenant1", "zone.123.4", 3, 63333);
  ASSERT_TRUE(sched_t.has_value());
  EXPECT_EQ(*sched_t, "20717.tenant1.zone.123.4.3.63333");
}

TEST(RadosNames, HandlesZeroWorkerOrShardCountAndNegativeDay) {
  EXPECT_EQ(worker_id(123, 0), 0);
  EXPECT_EQ(worker_id(123, -4), 0);
  EXPECT_EQ(object_shard_id(123, 0), 0U);
  expect_invalid(schedule_oid(-1, "", "b", 0, 0));
}

TEST(RadosNames, ComputesDayIndexAndEffectiveNamespace) {
  EXPECT_EQ(day_index(0, 86400).value(), 0);
  EXPECT_EQ(day_index(1789948800, 86400).value(), 20717);
  EXPECT_EQ(day_index(119, 60).value(), 1);
  EXPECT_EQ(day_index(120, 60).value(), 2);

  expect_invalid(day_index(-1, 60));
  expect_invalid(day_index(100, 0));
  expect_invalid(day_index(100, 86401));

  EXPECT_EQ(effective_namespace("tiering-v1", 60), "tiering-v1-d60");
}

TEST(RadosNames, ParsesCanonicalDecimalsAndDaySecondsStrictly) {
  EXPECT_EQ(parse_day_seconds("1").value(), 1);
  EXPECT_EQ(parse_day_seconds("60").value(), 60);
  EXPECT_EQ(parse_day_seconds("86400").value(), 86400);

  for (const std::string_view bad : {"", "0", "86401", "-1", "+60", "060", "abc", " 60", "60 "}) {
    expect_invalid(parse_day_seconds(bad), bad);
  }

  EXPECT_EQ(parse_canonical_int64("0").value(), 0);
  EXPECT_EQ(parse_canonical_int64("9223372036854775807").value(),
            std::numeric_limits<std::int64_t>::max());
  expect_invalid(parse_canonical_int64("9223372036854775808"));
  expect_invalid(parse_canonical_int64(std::string_view("1\0", 2)));
  expect_invalid(parse_canonical_int64("00"));
  expect_invalid(parse_canonical_int64("01"));
  expect_invalid(parse_canonical_int64("-1"));
  expect_invalid(parse_canonical_int64("+1"));

  EXPECT_EQ(
      parse_canonical_uint64("18446744073709551615", 0, std::numeric_limits<std::uint64_t>::max())
          .value(),
      std::numeric_limits<std::uint64_t>::max());
  expect_invalid(
      parse_canonical_uint64("18446744073709551616", 0, std::numeric_limits<std::uint64_t>::max()));
  expect_invalid(parse_canonical_uint64("0", 1, 10));
  expect_invalid(parse_canonical_uint64("11", 1, 10));
}

TEST(RadosNames, ValidatesBaseNamespacePattern) {
  EXPECT_TRUE(validate_base_namespace("a").has_value());
  EXPECT_TRUE(validate_base_namespace("0").has_value());
  EXPECT_TRUE(validate_base_namespace("tiering-v1").has_value());
  EXPECT_TRUE(validate_base_namespace(std::string(63, 'a')).has_value());

  expect_invalid(validate_base_namespace(""));
  expect_invalid(validate_base_namespace(std::string(64, 'a')));
  expect_invalid(validate_base_namespace("-bad"));
  expect_invalid(validate_base_namespace("Upper"));
  expect_invalid(validate_base_namespace("bad_char"));
  expect_invalid(validate_base_namespace("bad.dot"));
  expect_invalid(validate_base_namespace(std::string_view("a\0b", 3)));
}

}  // namespace
}  // namespace tiering
