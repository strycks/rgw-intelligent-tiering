// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/go_json.h"

#include <gtest/gtest.h>

#include <bit>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <ios>
#include <limits>
#include <sstream>
#include <string>

#include "tiering/error.h"

namespace tiering {
namespace {

std::uint8_t hex_nibble(char ch) {
  if (ch >= '0' && ch <= '9') {
    return static_cast<std::uint8_t>(ch - '0');
  }
  return static_cast<std::uint8_t>(ch - 'a' + 10);
}

std::string from_hex(const std::string& hex) {
  std::string out;
  out.reserve(hex.size() / 2);
  for (std::size_t i = 0; i < hex.size(); i += 2) {
    out.push_back(static_cast<char>((hex_nibble(hex[i]) << 4) | hex_nibble(hex[i + 1])));
  }
  return out;
}

TEST(GoJson, MatchesGoEncodingJsonGoldenVectors) {
  const std::string path = std::string(TIERING_CORE_FIXTURE_DIR) + "/go_json_golden.txt";
  std::ifstream in(path);
  ASSERT_TRUE(in.is_open()) << "failed to open fixture: " << path;

  std::size_t num_count = 0;
  std::size_t str_count = 0;
  std::string line;
  while (std::getline(in, line)) {
    if (line.empty() || line[0] == '#') {
      continue;
    }
    if (line.rfind("N ", 0) == 0) {
      std::istringstream ss(line.substr(2));
      std::uint64_t bits = 0;
      std::string expected;
      ASSERT_TRUE(ss >> std::hex >> bits >> expected) << line;
      const auto got = go_json_format_number(std::bit_cast<double>(bits));
      ASSERT_TRUE(got.has_value()) << line;
      EXPECT_EQ(*got, expected) << "number mismatch on line: " << line;
      ++num_count;
    } else if (line.rfind("S ", 0) == 0) {
      const std::size_t space = line.find(' ', 2);
      ASSERT_NE(space, std::string::npos) << line;
      const std::string raw = from_hex(line.substr(2, space - 2));
      const std::string expected = line.substr(space + 1);
      std::string got;
      go_json_append_string(got, raw, true);
      EXPECT_EQ(got, expected) << "string mismatch on line: " << line;
      ++str_count;
    } else {
      FAIL() << "unexpected fixture record: " << line;
    }
  }
  EXPECT_GT(num_count, 0U);
  EXPECT_GT(str_count, 0U);
}

TEST(GoJson, RejectsNonFiniteNumbers) {
  EXPECT_FALSE(go_json_format_number(std::numeric_limits<double>::quiet_NaN()).has_value());
  EXPECT_FALSE(go_json_format_number(std::numeric_limits<double>::infinity()).has_value());
  EXPECT_FALSE(go_json_format_number(-std::numeric_limits<double>::infinity()).has_value());

  const auto doc = GoJson::object({{"bad", std::numeric_limits<double>::quiet_NaN()}});
  const auto res = go_json_dump(doc);
  ASSERT_FALSE(res.has_value());
  EXPECT_EQ(res.error().kind, ErrorKind::kInvalid);
}

TEST(GoJson, CanDisableHtmlEscaping) {
  std::string got;
  go_json_append_string(got, "a<b&c>d\u2028", false);
  EXPECT_EQ(got, "\"a<b&c>d\\u2028\"");
}

TEST(GoJson, PreservesObjectOrderCompactAndIndented) {
  const auto doc = GoJson::object({
      {"zeta", 1},
      {"alpha", GoJson::array({GoJson(true), GoJson(nullptr), GoJson(1e-6), GoJson(1e-7)})},
      {"empty_obj", GoJson::object({})},
      {"empty_arr", GoJson::array({})},
      {"tag", "<ok>"},
  });

  const auto compact = go_json_dump(doc, false);
  ASSERT_TRUE(compact.has_value());
  EXPECT_EQ(
      *compact,
      R"({"zeta":1,"alpha":[true,null,0.000001,1e-7],"empty_obj":{},"empty_arr":[],"tag":"\u003cok\u003e"})");

  const auto indented = go_json_dump(doc, true);
  ASSERT_TRUE(indented.has_value());
  EXPECT_EQ(*indented,
            "{\n"
            "  \"zeta\": 1,\n"
            "  \"alpha\": [\n"
            "    true,\n"
            "    null,\n"
            "    0.000001,\n"
            "    1e-7\n"
            "  ],\n"
            "  \"empty_obj\": {},\n"
            "  \"empty_arr\": [],\n"
            "  \"tag\": \"\\u003cok\\u003e\"\n"
            "}");
}

TEST(GoJson, FormatsSignedAndLargeIntegers) {
  const auto doc = GoJson::object({
      {"neg", static_cast<std::int64_t>(-9223372036854775807LL - 1)},
      {"max_u64", std::numeric_limits<std::uint64_t>::max()},
  });
  const auto compact = go_json_dump(doc, false);
  ASSERT_TRUE(compact.has_value());
  EXPECT_EQ(*compact, R"({"neg":-9223372036854775808,"max_u64":18446744073709551615})");
}

}  // namespace
}  // namespace tiering
