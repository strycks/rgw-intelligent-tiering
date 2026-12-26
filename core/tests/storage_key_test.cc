// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/storage_key.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <set>
#include <string>
#include <string_view>

#include "test_helpers.h"
#include "tiering/error.h"

namespace tiering {
namespace {

std::string to_hex(std::string_view bytes) {
  constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(bytes.size() * 2);
  for (const char ch : bytes) {
    const auto b = static_cast<std::uint8_t>(ch);
    out.push_back(kHex[b >> 4]);
    out.push_back(kHex[b & 0x0F]);
  }
  return out;
}

TEST(StorageKey, RoundTripsUnversionedAndVersionedKeys) {
  const auto unversioned = build_storage_key("report", 'u', "");
  ASSERT_TRUE(unversioned.has_value());
  EXPECT_EQ(to_hex(*unversioned), "7265706f7274");

  const auto parsed_u = parse_storage_key(*unversioned);
  ASSERT_TRUE(parsed_u.has_value());
  EXPECT_EQ(parsed_u->object_name, "report");
  EXPECT_TRUE(parsed_u->version_id.empty());
  EXPECT_FALSE(parsed_u->is_versioned);

  const auto versioned = build_storage_key("report", 'v', "v1.2");
  ASSERT_TRUE(versioned.has_value());
  const auto parsed_v = parse_storage_key(*versioned);
  ASSERT_TRUE(parsed_v.has_value());
  EXPECT_EQ(parsed_v->object_name, "report");
  EXPECT_EQ(parsed_v->version_id, "v1.2");
  EXPECT_TRUE(parsed_v->is_versioned);
}

TEST(StorageKey, BuildsGoldenUtf8AndVersionedKeys) {
  const auto k2 = build_storage_key("report", 'v', "123");
  ASSERT_TRUE(k2.has_value());
  EXPECT_EQ(to_hex(*k2), "7265706f7274ff313233");

  const auto k3 = build_storage_key("tài-liệu", 'v', "V1");
  ASSERT_TRUE(k3.has_value());
  EXPECT_EQ(to_hex(*k3), "74c3a0692d6c69e1bb8775ff5631");
}

TEST(StorageKey, RejectsMalformedAccessEventInputs) {
  expect_invalid(build_storage_key("", 'u', ""));
  expect_invalid(build_storage_key("rep\xffort", 'u', ""));
  expect_invalid(build_storage_key("report", 'v',
                                   "12\xff"
                                   "3"));
  expect_invalid(build_storage_key("bad\x80utf8", 'u', ""));
  expect_invalid(build_storage_key(std::string_view("rep\0ort", 7), 'u', ""));
  expect_invalid(build_storage_key("report", 'v', std::string_view("a\0b", 3)));
  expect_invalid(build_storage_key("report", 'u', "v1"));
  expect_invalid(build_storage_key("report", 'u', "null"));
  expect_invalid(build_storage_key("report", 'v', ""));
  expect_invalid(build_storage_key("report", 'v', "null"));
  expect_invalid(build_storage_key("report", 'x', ""));

  expect_invalid(parse_storage_key(""));
  expect_invalid(
      parse_storage_key("report\xff"
                        "123\xff"
                        "extra"));
  expect_invalid(
      parse_storage_key("\xff"
                        "123"));
  expect_invalid(parse_storage_key("report\xff"));
  expect_invalid(parse_storage_key("report\xffnull"));
  expect_invalid(parse_storage_key("bad\x80utf8"));
  expect_invalid(parse_storage_key("bad\x80utf8\xffv1"));
  expect_invalid(parse_storage_key(std::string_view("rep\0ort", 7)));
  expect_invalid(
      parse_storage_key(std::string_view("report\xff"
                                         "a\0b",
                                         10)));
}

TEST(StorageKey, KeepsDistinctNamesAndVersionsCollisionFree) {
  const auto k1 = build_storage_key("report", 'u', "");
  const auto k2 = build_storage_key("report.123", 'u', "");
  const auto k3 = build_storage_key("reportÿ123", 'u', "");
  const auto k4 = build_storage_key("report", 'v', "123");
  const auto k5 = build_storage_key("report", 'v', "456");
  ASSERT_TRUE(k1 && k2 && k3 && k4 && k5);

  const std::array<std::string, 5> keys = {*k1, *k2, *k3, *k4, *k5};
  const std::set<std::string> unique(keys.begin(), keys.end());
  EXPECT_EQ(unique.size(), keys.size());
  EXPECT_NE(to_hex(*k3).find("c3bf"), std::string::npos);
}

TEST(StorageKey, TransitionBuilderNormalizesNullAndMatchesValidatorLimits) {
  const auto k1 = build_transition_storage_key("report", "");
  ASSERT_TRUE(k1.has_value());
  EXPECT_EQ(*k1, "report");

  const auto k2 = build_transition_storage_key("report", "null");
  ASSERT_TRUE(k2.has_value());
  EXPECT_EQ(*k2, "report");

  const auto k3 = build_transition_storage_key("report", "v1");
  ASSERT_TRUE(k3.has_value());
  EXPECT_EQ(to_hex(*k3), "7265706f7274ff7631");

  const auto k4 = build_transition_storage_key("tài-liệu", "v2");
  ASSERT_TRUE(k4.has_value());
  EXPECT_EQ(*k4, std::string("tài-liệu") + '\xff' + "v2");
  const auto parsed_k4 = parse_transition_storage_key(*k4);
  ASSERT_TRUE(parsed_k4.has_value());
  EXPECT_EQ(parsed_k4->object_name, "tài-liệu");
  EXPECT_EQ(parsed_k4->version_id, "v2");
  EXPECT_TRUE(parsed_k4->is_versioned);

  expect_invalid(build_transition_storage_key("", "v1"));
  expect_invalid(
      build_transition_storage_key("report\xff"
                                   "bad",
                                   "v1"));
  expect_invalid(build_transition_storage_key("report",
                                              "v\xff"
                                              "1"));
  expect_invalid(build_transition_storage_key(std::string_view("rep\0ort", 7), "v1"));
  expect_invalid(build_transition_storage_key("\xc3\x28", "v1"));
  expect_invalid(parse_transition_storage_key("\xc3\x28"));

  const std::string max_ok(kMaxTransitionStorageKeyLength, 'a');
  const std::string too_long(kMaxTransitionStorageKeyLength + 1, 'a');
  EXPECT_TRUE(parse_storage_key(too_long).has_value());
  EXPECT_TRUE(validate_transition_storage_key(max_ok).has_value());
  expect_invalid(validate_transition_storage_key(too_long));
  expect_invalid(validate_transition_storage_key(""));
  expect_invalid(validate_transition_storage_key("report\xffnull"));
  expect_invalid(
      validate_transition_storage_key("a\xff"
                                      "b\xff"
                                      "c"));
}

TEST(StorageKey, AllowsNonUtf8VersionIdWhileRejectingInvalidUtf8ObjectName) {
  const std::string version_with_raw_byte("obj\xff\x80", 5);
  const auto parsed = parse_storage_key(version_with_raw_byte);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_EQ(parsed->object_name, "obj");
  EXPECT_EQ(parsed->version_id, std::string("\x80", 1));
  EXPECT_TRUE(parsed->is_versioned);
  EXPECT_TRUE(validate_transition_storage_key(version_with_raw_byte).has_value());

  EXPECT_FALSE(is_valid_utf8("\xc0\xaf"));          // Overlong 2-byte.
  EXPECT_FALSE(is_valid_utf8("\xe0\x80\xaf"));      // Overlong 3-byte.
  EXPECT_FALSE(is_valid_utf8("\xed\xa0\x80"));      // UTF-16 surrogate.
  EXPECT_FALSE(is_valid_utf8("\xf0\x80\x80\x80"));  // Overlong 4-byte.
  EXPECT_FALSE(is_valid_utf8("\xf4\x90\x80\x80"));  // Above U+10FFFF.
  EXPECT_FALSE(is_valid_utf8("\xf5\x80\x80\x80"));  // Invalid leading byte 0xF5.
  EXPECT_FALSE(is_valid_utf8("\xc3"));              // Truncated sequence.
  EXPECT_TRUE(is_valid_utf8("hello"));              // Plain ASCII.
  EXPECT_TRUE(is_valid_utf8("\xf0\x9f\x98\x80"));   // 4-byte emoji U+1F600.
  EXPECT_TRUE(is_valid_utf8("\xf4\x8f\xbf\xbf"));   // U+10FFFF.
  EXPECT_TRUE(is_valid_utf8("tài-liệu"));
}

TEST(StorageKey, ReportsExactParseReasonsAndCheckOrder) {
  const auto expect_reason = [](const Result<ParsedStorageKey>& result, std::string_view expected,
                                std::string_view context) {
    ASSERT_FALSE(result.has_value()) << context;
    EXPECT_EQ(result.error().kind, ErrorKind::kInvalid) << context;
    EXPECT_EQ(result.error().message, expected) << context;
  };

  struct Case {
    std::string_view name;
    std::string key;
    std::string_view expected;
  };

  const std::string long_valid_key(kMaxTransitionStorageKeyLength + 1, 'a');
  const std::string long_invalid_utf8_key =
      std::string(kMaxTransitionStorageKeyLength, 'a') + "\xc3\x28";

  const std::array<Case, 10> cases = {{
      {.name = "empty", .key = "", .expected = "empty storage key"},
      {.name = "multiple_delimiters",
       .key = std::string("a\xff"
                          "b\xff"
                          "c",
                          5),
       .expected = "multiple 0xFF delimiters in storage key"},
      {.name = "empty_object_name",
       .key = std::string("\xff"
                          "v1",
                          3),
       .expected = "empty object name before 0xFF delimiter"},
      {.name = "empty_version_id",
       .key = std::string("obj\xff", 4),
       .expected = "empty version ID after 0xFF delimiter"},
      {.name = "null_version_id",
       .key = std::string("obj\xffnull", 8),
       .expected = "version ID cannot be 'null' when delimited with 0xFF"},
      {.name = "nul_unversioned",
       .key = std::string("ob\0j", 4),
       .expected = "key contains embedded NUL byte"},
      {.name = "nul_versioned",
       .key = std::string("obj\xff"
                          "v\0"
                          "1",
                          7),
       .expected = "key contains embedded NUL byte"},
      {.name = "invalid_utf8_unversioned",
       .key = "bad\x80utf8",
       .expected = "object name is not valid UTF-8"},
      {.name = "invalid_utf8_versioned",
       .key = "bad\x80utf8\xffv1",
       .expected = "object name is not valid UTF-8"},
      {.name = "nul_plus_two_delimiters_order",
       .key = std::string("a\0b\xff"
                          "c\xff"
                          "d",
                          7),
       .expected = "multiple 0xFF delimiters in storage key"},
  }};

  for (const auto& tc : cases) {
    expect_reason(parse_storage_key(tc.key), tc.expected, tc.name);
    expect_reason(parse_transition_storage_key(tc.key), tc.expected, tc.name);
  }

  expect_reason(parse_transition_storage_key(long_valid_key), "storage key exceeds 4096 bytes",
                "long_valid_key");
  expect_reason(parse_transition_storage_key(long_invalid_utf8_key),
                "object name is not valid UTF-8", "long_invalid_utf8_order");
}

}  // namespace
}  // namespace tiering
