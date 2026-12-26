// SPDX-License-Identifier: LGPL-2.1-or-later
#include "access_wire.h"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstring>
#include <random>
#include <span>
#include <string>
#include <string_view>

#include "tiering/access_event.h"

namespace {
using tiering::AccessEvent;

field view(const std::string& s) { return {s.data(), s.size()}; }

void check(const AccessEvent& event, wire_status status = WIRE_OK, size_t limit = 0) {
  identity id{view(event.bucket.tenant),
              view(event.bucket.instance),
              view(event.bucket_name),
              view(event.object_name),
              event.kind,
              view(event.instance)};
  packet out{};
  ASSERT_EQ(encode_packet(&id, limit, &out), status);
  auto expected = tiering::encode_access_event(event, limit);
  ASSERT_EQ(expected.has_value(), status == WIRE_OK);
  if (expected) {
    ASSERT_EQ(out.size, expected->size());
    EXPECT_EQ(std::memcmp(expected->data(), out.bytes, out.size), 0);
    EXPECT_EQ(tiering::decode_access_event(std::as_bytes(std::span(out.bytes, out.size))), event);
  }
}

TEST(AccessWire, MatchesGoldenAndVietnamesePackets) {
  check({{"", "b"}, "n", "o", 'u', ""});
  check({{"tenant1", "zone.123.4"}, "bán-hàng", "tài-liệu/đồ-thị.png", 'v', "V1"});
}

TEST(AccessWire, MatchesCoreForRandomIdentities) {
  std::mt19937 rng(42);
  auto random_text = [&] {
    std::string s;
    for (auto n = 1 + rng() % 500; n; --n) {
      s += static_cast<char>(1 + rng() % 127);
    }
    return s;
  };
  for (int i = 0; i < 1500; ++i) {
    bool versioned = rng() % 2 != 0;
    check({{random_text(), random_text()},
           random_text(),
           random_text() + "🌱",
           versioned ? 'v' : 'u',
           versioned ? random_text() : ""});
  }
}

TEST(AccessWire, MatchesCoreAroundPayloadLimitWithMultibyteFields) {
  std::mt19937 rng(123);
  constexpr std::array<std::string_view, 6> kLetters = {"đ", "ÿ", "ả", "竹", "🌱", "🦉"};
  auto text = [&](size_t bytes) {
    std::string s;
    while (bytes >= 4) {
      auto letter = kLetters[rng() % kLetters.size()];
      s += letter;
      bytes -= letter.size();
    }
    return s.append(bytes, 'a');
  };
  for (size_t i = 0; i < 1500; ++i) {
    const size_t payload = tiering::kAccessEventMaxPayloadSize - 4 + rng() % 9;
    size_t remaining = payload - 21;
    auto part = [&] {
      const size_t length = 4 + rng() % 1000;
      remaining -= length;
      return text(length);
    };
    AccessEvent event{{part(), part()}, part(), part(), 'v', text(remaining)};
    check(event, payload > tiering::kAccessEventMaxPayloadSize ? IDENTITY_TOO_LARGE : WIRE_OK);
  }
}

TEST(AccessWire, ReportsMalformedIdentityBeforeOversizedField) {
  auto malformed = [](AccessEvent event, wire_status status) {
    auto small = tiering::encode_access_event(event);
    ASSERT_FALSE(small);
    event.bucket.tenant.assign(5000, 'a');
    auto large = tiering::encode_access_event(event);
    ASSERT_FALSE(large);
    ASSERT_EQ(large.error().message, small.error().message);
    check(event, status);
  };
  malformed({{"", "b"}, "n", "", 'u', ""}, EMPTY_REQUIRED);
  malformed({{"", "b"}, "n", "bad\xff", 'u', ""}, RAW_FF);
  malformed({{"", "b"}, "n", "bad\x80", 'u', ""}, INVALID_UTF8);
  malformed({{"", "b"}, "n", std::string("a\0b", 3), 'u', ""}, EMBEDDED_NUL);
  malformed({{"", "b"}, "n", "o", 'x', ""}, INVALID_KIND);
  malformed({{"", "b"}, "n", "o", 'v', "null"}, INVALID_INSTANCE);
  malformed({{"", "b"}, "n", "o", 'u', "v"}, INVALID_INSTANCE);
}

TEST(AccessWire, EnforcesLimitsAndReservedBytesInEveryField) {
  AccessEvent e{{"t", "b"}, "n", "o", 'v', "v"};
  check(e, IDENTITY_TOO_LARGE, 25);
  check(e, WIRE_OK, 26);
  for (auto* s :
       {&e.bucket.tenant, &e.bucket.instance, &e.bucket_name, &e.object_name, &e.instance}) {
    auto saved = *s;
    *s += '\0';
    check(e, EMBEDDED_NUL);
    *s = "a\xffz";
    check(e, RAW_FF);
    s->assign(4071, 'x');
    check(e);
    *s += 'x';
    check(e, IDENTITY_TOO_LARGE, 4097);
    s->assign(4097, 'x');
    check(e, IDENTITY_TOO_LARGE);
    *s = saved;
  }
}

TEST(AccessWire, RejectsMalformedKeysAndInconsistentVersions) {
  AccessEvent e{{"", "b"}, "n", "o", 'u', ""};
  for (auto* s : {&e.bucket.instance, &e.bucket_name, &e.object_name}) {
    s->clear();
    check(e, EMPTY_REQUIRED);
    *s = "x";
  }
  e.kind = 'x';
  check(e, INVALID_KIND);
  e.kind = 'v';
  check(e, INVALID_INSTANCE);
  e.instance = "null";
  check(e, INVALID_INSTANCE);
  e.kind = 'u';
  e.instance = "v";
  check(e, INVALID_INSTANCE);
  e.instance.clear();
  for (auto key : {"bad\x80key", "\xc0\x80", "\xe0\x80\x80", "\xed\xa0\x80", "\xf0\x80\x80\x80",
                   "\xf4\x90\x80\x80", "\xf5", "\xc2", "\xe1\x80", "\xf1\x80\x80", "\xc2!"}) {
    e.object_name = key;
    check(e, INVALID_UTF8);
  }
}
}  // namespace
