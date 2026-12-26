// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/access_event.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "test_helpers.h"
#include "tiering/storage_key.h"

namespace tiering {
namespace {

constexpr std::string_view kGoldenMinimalHex =
    "524757410100000000000018000000000000000162000000016e000000016f7500000000";

std::uint8_t hex_nibble(char ch) {
  if (ch >= '0' && ch <= '9') {
    return static_cast<std::uint8_t>(ch - '0');
  }
  if (ch >= 'a' && ch <= 'f') {
    return static_cast<std::uint8_t>(10 + (ch - 'a'));
  }
  ADD_FAILURE() << "invalid hex char: " << ch;
  return 0;
}

std::vector<std::byte> from_hex(std::string_view hex) {
  std::vector<std::byte> out;
  out.reserve(hex.size() / 2);
  for (std::size_t i = 0; i + 1 < hex.size(); i += 2) {
    out.push_back(static_cast<std::byte>((hex_nibble(hex[i]) << 4) | hex_nibble(hex[i + 1])));
  }
  return out;
}

std::string to_hex(std::span<const std::byte> bytes) {
  constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(bytes.size() * 2);
  for (const std::byte b : bytes) {
    const auto v = std::to_integer<std::uint8_t>(b);
    out.push_back(kHex[v >> 4]);
    out.push_back(kHex[v & 0x0F]);
  }
  return out;
}

std::vector<std::byte> bytes_of(std::string_view s) {
  std::vector<std::byte> out;
  out.reserve(s.size());
  for (const char ch : s) {
    out.push_back(static_cast<std::byte>(static_cast<std::uint8_t>(ch)));
  }
  return out;
}

TEST(AccessEvent, MatchesGoldenMinimalDatagramInBothDirections) {
  const AccessEvent event{
      .bucket = {.tenant = "", .instance = "b"},
      .bucket_name = "n",
      .object_name = "o",
      .kind = 'u',
      .instance = "",
  };
  const auto encoded = encode_access_event(event);
  ASSERT_TRUE(encoded.has_value());
  EXPECT_EQ(to_hex(*encoded), kGoldenMinimalHex);

  const auto decoded = decode_access_event(*encoded);
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(*decoded, event);

  const auto key = build_storage_key(decoded->object_name, decoded->kind, decoded->instance);
  ASSERT_TRUE(key.has_value());
  EXPECT_EQ(*key, "o");
}

TEST(AccessEvent, RoundTripsVersionedUtf8AndRespectsPayloadLimit) {
  const AccessEvent event{
      .bucket = {.tenant = "tenant1", .instance = "zone.123.4"},
      .bucket_name = "docs",
      .object_name = "tài-liệu",
      .kind = 'v',
      .instance = "V1",
  };
  const auto encoded = encode_access_event(event);
  ASSERT_TRUE(encoded.has_value());
  EXPECT_EQ(decode_access_event(*encoded).value(), event);

  const std::size_t payload_size = encoded->size() - kAccessEventHeaderSize;
  EXPECT_TRUE(encode_access_event(event, payload_size).has_value());
  expect_invalid(encode_access_event(event, payload_size - 1));
  expect_invalid(decode_access_event(*encoded, payload_size - 1));

  // Limit of 0 or above the maximum falls back to kAccessEventMaxPayloadSize.
  EXPECT_TRUE(decode_access_event(*encoded, 0).has_value());
  EXPECT_TRUE(decode_access_event(*encoded, kAccessEventMaxPayloadSize + 100).has_value());
}

TEST(AccessEvent, RejectsMalformedHeadersLengthsAndFields) {
  expect_invalid(decode_access_event(bytes_of("RGWA\x01\x00")));
  expect_invalid(
      decode_access_event(bytes_of(std::string_view("BADM\x01\x00\x00\x00\x00\x00\x00\x01"
                                                    "a",
                                                    13))));
  expect_invalid(
      decode_access_event(bytes_of(std::string_view("RGWA\x02\x00\x00\x00\x00\x00\x00\x01"
                                                    "a",
                                                    13))));
  expect_invalid(
      decode_access_event(bytes_of(std::string_view("RGWA\x00\x00\x00\x00\x00\x00\x00\x01"
                                                    "a",
                                                    13))));
  expect_invalid(
      decode_access_event(bytes_of(std::string_view("RGWA\x01\x01\x00\x00\x00\x00\x00\x01"
                                                    "a",
                                                    13))));
  expect_invalid(
      decode_access_event(bytes_of(std::string_view("RGWA\x01\x00\x01\x00\x00\x00\x00\x01"
                                                    "a",
                                                    13))));
  expect_invalid(
      decode_access_event(bytes_of(std::string_view("RGWA\x01\x00\x00\x00\x00\x00\x00\x05"
                                                    "ab",
                                                    14))));
  expect_invalid(
      decode_access_event(bytes_of(std::string_view("RGWA\x01\x00\x00\x00\x00\x00\x00\x00", 12))));

  const AccessEvent valid{
      .bucket = {.tenant = "", .instance = "b"},
      .bucket_name = "n",
      .object_name = "o",
      .kind = 'u',
      .instance = "",
  };
  auto bad = valid;
  bad.bucket.instance = "";
  expect_invalid(encode_access_event(bad));

  bad = valid;
  bad.bucket.tenant = std::string("a\0b", 3);
  expect_invalid(encode_access_event(bad));

  bad = valid;
  bad.object_name = "o\xff";
  expect_invalid(encode_access_event(bad));

  bad = valid;
  bad.object_name = "\xc3\x28";
  expect_invalid(encode_access_event(bad));

  bad = valid;
  bad.kind = 'v';
  bad.instance = "null";
  expect_invalid(encode_access_event(bad));

  bad = valid;
  bad.kind = 'u';
  bad.instance = "v1";
  expect_invalid(encode_access_event(bad));

  bad = valid;
  bad.kind = 'x';
  expect_invalid(encode_access_event(bad));

  // Trailing byte appended to golden frame.
  auto trailing = from_hex(kGoldenMinimalHex);
  trailing.push_back(std::byte{0x00});
  expect_invalid(decode_access_event(trailing));
}

TEST(AccessEvent, SurvivesEveryTruncationAndSingleByteMutationOfGoldenFrame) {
  const std::vector<std::byte> golden = from_hex(kGoldenMinimalHex);

  for (std::size_t len = 0; len < golden.size(); ++len) {
    EXPECT_FALSE(decode_access_event(std::span<const std::byte>(golden.data(), len)).has_value())
        << "truncated len=" << len;
  }

  for (std::size_t i = 0; i < golden.size(); ++i) {
    for (int bit = 0; bit < 8; ++bit) {
      std::vector<std::byte> mutated = golden;
      mutated[i] ^= static_cast<std::byte>(1U << bit);
      const auto decoded = decode_access_event(mutated);
      if (decoded.has_value()) {
        const auto reencoded = encode_access_event(*decoded);
        ASSERT_TRUE(reencoded.has_value());
        EXPECT_EQ(*reencoded, mutated) << "byte=" << i << " bit=" << bit;
      }
    }
    std::vector<std::byte> inverted = golden;
    inverted[i] ^= std::byte{0xFF};
    const auto decoded = decode_access_event(inverted);
    if (decoded.has_value()) {
      const auto reencoded = encode_access_event(*decoded);
      ASSERT_TRUE(reencoded.has_value());
      EXPECT_EQ(*reencoded, inverted) << "inverted byte=" << i;
    }
  }
}

}  // namespace
}  // namespace tiering
