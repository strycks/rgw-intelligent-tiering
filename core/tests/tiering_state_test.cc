// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/tiering_state.h"

#include <gtest/gtest.h>

#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "test_helpers.h"

namespace tiering {
namespace {

constexpr std::string_view kGoldenSteadyHex =
    "010000000000000000000007400400000000000000000000000050f000000000000050f5000000000000002a";
constexpr std::string_view kGoldenPendingHex =
    "0102000000000000000000083fe800000000000000000000000050f0ffffffffffffffff000000000000002a"
    "000001a0c4506c0004434f4c441030313233343536373839616263646566";
constexpr std::string_view kGoldenDeletedHex =
    "010100000000000000000009000000000000000000000000000050f100000000000050f20000000000000032";
constexpr std::string_view kGoldenOldDeletedHex =
    "010100000000000000000009000000000000000000000000000050f1ffffffffffffffff0000000000000032";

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

void write_u64_be(std::span<std::byte> dst, std::uint64_t value) {
  for (std::size_t i = 0; i < 8; ++i) {
    dst[7 - i] = static_cast<std::byte>(value & 0xFFU);
    value >>= 8;
  }
}

std::uint64_t read_u64_be(std::span<const std::byte> src) {
  std::uint64_t value = 0;
  for (std::size_t i = 0; i < 8; ++i) {
    value = (value << 8) | std::to_integer<std::uint8_t>(src[i]);
  }
  return value;
}

void check_truncations_and_mutations(std::string_view hex, bool allow_neg_zero_norm) {
  const std::vector<std::byte> golden = from_hex(hex);
  for (std::size_t len = 0; len < golden.size(); ++len) {
    EXPECT_FALSE(decode_tiering_state(std::span<const std::byte>(golden.data(), len)).has_value())
        << "truncated len=" << len;
  }
  for (std::size_t i = 0; i < golden.size(); ++i) {
    for (int bit = 0; bit < 8; ++bit) {
      std::vector<std::byte> mutated = golden;
      mutated[i] ^= static_cast<std::byte>(1U << bit);
      const auto decoded = decode_tiering_state(mutated);
      if (decoded.has_value()) {
        const auto reencoded = encode_tiering_state(*decoded);
        ASSERT_TRUE(reencoded.has_value());
        if (allow_neg_zero_norm && i == 12 && bit == 7 &&
            read_u64_be(std::span<const std::byte>(mutated).subspan(12, 8)) ==
                0x8000000000000000ULL) {
          EXPECT_EQ(*reencoded, golden);
        } else {
          EXPECT_EQ(*reencoded, mutated) << "byte=" << i << " bit=" << bit;
        }
      }
    }
    std::vector<std::byte> inverted = golden;
    inverted[i] ^= std::byte{0xFF};
    const auto decoded = decode_tiering_state(inverted);
    if (decoded.has_value()) {
      const auto reencoded = encode_tiering_state(*decoded);
      ASSERT_TRUE(reencoded.has_value());
      EXPECT_EQ(*reencoded, inverted) << "inverted byte=" << i;
    }
  }
}

TEST(TieringState, RoundTripsGoldenSteadyPendingAndDeletedVectors) {
  const auto steady = decode_tiering_state(from_hex(kGoldenSteadyHex));
  ASSERT_TRUE(steady.has_value());
  EXPECT_EQ(steady->generation, 7U);
  EXPECT_EQ(steady->score, 2.5);
  EXPECT_EQ(steady->last_eval_day, 20720);
  EXPECT_EQ(steady->next_eval_day, 20725);
  EXPECT_EQ(steady->last_cnt, 42);
  EXPECT_FALSE(steady->deleted);
  EXPECT_FALSE(steady->pending.has_value());
  EXPECT_EQ(to_hex(encode_tiering_state(*steady).value()), kGoldenSteadyHex);

  const auto pending = decode_tiering_state(from_hex(kGoldenPendingHex));
  ASSERT_TRUE(pending.has_value());
  EXPECT_EQ(pending->generation, 8U);
  EXPECT_EQ(pending->score, 0.75);
  EXPECT_EQ(pending->last_eval_day, 20720);
  EXPECT_EQ(pending->next_eval_day, -1);
  EXPECT_EQ(pending->last_cnt, 42);
  EXPECT_FALSE(pending->deleted);
  const PendingTransition expected_pending{
      .lease_until_unix_ms = 1790000000000ULL,
      .target = "COLD",
      .job_id = "0123456789abcdef",
  };
  EXPECT_EQ(pending->pending, expected_pending);
  EXPECT_EQ(to_hex(encode_tiering_state(*pending).value()), kGoldenPendingHex);

  const auto deleted = decode_tiering_state(from_hex(kGoldenDeletedHex));
  ASSERT_TRUE(deleted.has_value());
  EXPECT_EQ(deleted->generation, 9U);
  EXPECT_EQ(deleted->score, 0.0);
  EXPECT_EQ(deleted->last_eval_day, 20721);
  EXPECT_EQ(deleted->next_eval_day, 20722);
  EXPECT_EQ(deleted->last_cnt, 50);
  EXPECT_TRUE(deleted->deleted);
  EXPECT_FALSE(deleted->pending.has_value());
  EXPECT_EQ(to_hex(encode_tiering_state(*deleted).value()), kGoldenDeletedHex);
}

TEST(TieringState, RejectsCorruptEncodingsAndInvariantViolations) {
  const std::vector<std::byte> base = from_hex(kGoldenSteadyHex);
  const auto check_invalid = [](std::span<const std::byte> data) {
    expect_invalid(decode_tiering_state(data));
  };

  auto bad = base;
  bad[0] = std::byte{2};
  check_invalid(bad);

  bad = base;
  bad[1] = std::byte{0x04};
  check_invalid(bad);

  bad = base;
  bad[1] = static_cast<std::byte>(kStateFlagDeleted | kStateFlagPending);
  check_invalid(bad);

  bad = base;
  bad[2] = std::byte{1};
  check_invalid(bad);

  check_invalid(std::span<const std::byte>(base.data(), 43));

  bad = base;
  bad.push_back(std::byte{0x00});
  check_invalid(bad);

  bad = base;
  write_u64_be(std::span<std::byte>(bad).subspan(12, 8),
               std::bit_cast<std::uint64_t>(std::numeric_limits<double>::quiet_NaN()));
  check_invalid(bad);

  bad = base;
  write_u64_be(std::span<std::byte>(bad).subspan(12, 8),
               std::bit_cast<std::uint64_t>(std::numeric_limits<double>::infinity()));
  check_invalid(bad);

  bad = base;
  write_u64_be(std::span<std::byte>(bad).subspan(12, 8), std::bit_cast<std::uint64_t>(-1.0));
  check_invalid(bad);

  bad = base;
  write_u64_be(std::span<std::byte>(bad).subspan(36, 8),
               std::bit_cast<std::uint64_t>(std::int64_t{-5}));
  check_invalid(bad);

  bad = base;
  write_u64_be(std::span<std::byte>(bad).subspan(28, 8), std::uint64_t{20720});
  check_invalid(bad);

  const std::vector<std::byte> pending = from_hex(kGoldenPendingHex);
  bad = pending;
  bad[52] = std::byte{0};
  check_invalid(bad);

  bad = pending;
  bad[57] = std::byte{15};
  check_invalid(bad);

  bad = pending;
  bad.back() = std::byte{'G'};
  check_invalid(bad);

  bad = pending;
  write_u64_be(std::span<std::byte>(bad).subspan(28, 8), std::uint64_t{20725});
  check_invalid(bad);

  const std::vector<std::byte> deleted = from_hex(kGoldenDeletedHex);
  bad = deleted;
  write_u64_be(std::span<std::byte>(bad).subspan(12, 8), std::bit_cast<std::uint64_t>(1.0));
  check_invalid(bad);

  // Tombstone without a scheduled GC day (old format).
  check_invalid(from_hex(kGoldenOldDeletedHex));

  // Encode-side tombstone checks.
  TieringState bad_tombstone{
      .generation = 9,
      .score = 0.0,
      .last_eval_day = 20721,
      .next_eval_day = -1,
      .last_cnt = 50,
      .deleted = true,
      .pending = std::nullopt,
  };
  expect_invalid(encode_tiering_state(bad_tombstone));

  bad_tombstone.next_eval_day = 20721;
  expect_invalid(encode_tiering_state(bad_tombstone));
}

TEST(TieringState, NormalizesNegativeZeroScoreToPositiveZero) {
  const TieringState state{
      .generation = 1,
      .score = std::copysign(0.0, -1.0),
      .last_eval_day = 100,
      .next_eval_day = -1,
      .last_cnt = 0,
      .deleted = false,
      .pending = std::nullopt,
  };
  const auto encoded = encode_tiering_state(state);
  ASSERT_TRUE(encoded.has_value());
  EXPECT_EQ(read_u64_be(std::span<const std::byte>(*encoded).subspan(12, 8)), 0U);

  std::vector<std::byte> with_neg_zero = *encoded;
  write_u64_be(std::span<std::byte>(with_neg_zero).subspan(12, 8), 0x8000000000000000ULL);
  const auto decoded = decode_tiering_state(with_neg_zero);
  ASSERT_TRUE(decoded.has_value());
  EXPECT_FALSE(std::signbit(decoded->score));
  EXPECT_EQ(encode_tiering_state(*decoded).value(), *encoded);
}

TEST(TieringState, SurvivesEveryTruncationAndSingleByteMutationOfGoldenVectors) {
  check_truncations_and_mutations(kGoldenSteadyHex, false);
  check_truncations_and_mutations(kGoldenPendingHex, false);
  check_truncations_and_mutations(kGoldenDeletedHex, true);
}

}  // namespace
}  // namespace tiering
