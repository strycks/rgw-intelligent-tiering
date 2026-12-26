// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/strict_json.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <format>
#include <map>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "test_helpers.h"

namespace tiering {
namespace {

using ::testing::ElementsAre;
using ::testing::HasSubstr;
using ::testing::Pair;

TEST(StrictJson, RejectsAnythingButOneObject) {
  for (const std::string_view text : {"", "[]", "1", "null", "{", "{} {}", "{}x", "{\"a\":1,}"}) {
    expect_invalid(parse_strict_json(text), text);
  }
  EXPECT_TRUE(parse_strict_json(" {} \n").has_value());
}

TEST(StrictJson, RejectsDuplicateKeysAtAnyDepth) {
  expect_invalid(parse_strict_json(R"({"a":1,"a":2})"));
  expect_invalid(parse_strict_json(R"({"o":[{"a":1,"b":{},"a":2}]})"));
  EXPECT_TRUE(parse_strict_json(R"({"a":{"a":1},"b":[{"a":1},{"a":2}]})").has_value());
}

TEST(StrictJson, RejectsNullAtAnyDepth) {
  const auto nested = parse_strict_json(R"({"a":{"b":null}})");
  expect_invalid(nested);
  EXPECT_THAT(nested.error().message, HasSubstr("\"a.b\""));

  const auto array_elem = parse_strict_json(R"({"a":[1,null]})");
  expect_invalid(array_elem);
  EXPECT_THAT(array_elem.error().message, HasSubstr("\"a[1]\""));

  const auto nested_obj_in_array = parse_strict_json(R"({"size_categories":[{"name":null}]})");
  expect_invalid(nested_obj_in_array);
  EXPECT_THAT(nested_obj_in_array.error().message, HasSubstr("\"size_categories[0].name\""));

  const auto nested_arrays = parse_strict_json(R"({"a":[[1,2],[null]]})");
  expect_invalid(nested_arrays);
  EXPECT_THAT(nested_arrays.error().message, HasSubstr("\"a[1][0]\""));

  const auto empty_key = parse_strict_json(R"({"":null})");
  expect_invalid(empty_key);
  EXPECT_THAT(empty_key.error().message, HasSubstr("\"\""));
}

TEST(JsonFields, ReadsEverySupportedType) {
  const auto document = parse_strict_json(
      R"({"b":true,"i":-3,"u":7,"d":2,"s":"x","o":4,"v":[1,2],"m":{"k":0.5},"n":{"z":1}})");
  ASSERT_TRUE(document.has_value());
  bool flag = false;
  int number = 0;
  std::uint64_t large = 0;
  double real = 0;
  std::string text;
  std::optional<int> maybe;
  std::vector<int> list;
  std::map<std::string, double> weights;
  nlohmann::json nested;
  ASSERT_TRUE(JsonFields(*document)
                  .required("b", flag)
                  .required("i", number)
                  .required("u", large)
                  .required("d", real)
                  .required("s", text)
                  .required("o", maybe)
                  .required("v", list)
                  .required("m", weights)
                  .required("n", nested)
                  .finish()
                  .has_value());
  EXPECT_TRUE(flag);
  EXPECT_EQ(number, -3);
  EXPECT_EQ(large, 7U);
  EXPECT_EQ(real, 2.0);
  EXPECT_EQ(text, "x");
  EXPECT_EQ(maybe, 4);
  EXPECT_THAT(list, ElementsAre(1, 2));
  EXPECT_THAT(weights, ElementsAre(Pair("k", 0.5)));
  EXPECT_EQ(nested.at("z"), 1);
}

TEST(JsonFields, KeepsTheDefaultOfAnAbsentOptionalField) {
  const nlohmann::json document = nlohmann::json::object();
  int number = 42;
  EXPECT_TRUE(JsonFields(document).optional("n", number).finish().has_value());
  EXPECT_EQ(number, 42);
}

TEST(JsonFields, NamesTheFieldInErrors) {
  const nlohmann::json document = {{"known", 1}, {"Extra", 2}};
  int number = 0;
  std::string text;
  const auto unknown = JsonFields(document, "policy").optional("known", number).finish();
  expect_invalid(unknown);
  EXPECT_THAT(unknown.error().message, HasSubstr("\"policy.Extra\""));

  const auto missing = JsonFields(document).required("extra", number).finish();
  expect_invalid(missing);
  EXPECT_THAT(missing.error().message, HasSubstr("\"extra\" is missing"));

  const auto wrong = JsonFields(document).optional("known", text).finish();
  expect_invalid(wrong);
  EXPECT_THAT(wrong.error().message, HasSubstr("\"known\" has a wrong type"));
}

TEST(JsonFields, RejectsIntegersThatDoNotFit) {
  const auto rejects = [](std::string_view value, auto number) {
    const auto document = parse_strict_json(std::format(R"({{"n":{}}})", value));
    return document.has_value() && !JsonFields(*document).optional("n", number).finish();
  };
  EXPECT_TRUE(rejects("1.0", int{}));
  EXPECT_TRUE(rejects("1e3", int{}));
  EXPECT_TRUE(rejects("2147483648", std::int32_t{}));
  EXPECT_TRUE(rejects("-1", std::uint64_t{}));
  EXPECT_TRUE(rejects("-0", std::uint64_t{}));
  EXPECT_FALSE(rejects("0", std::uint64_t{}));
  EXPECT_FALSE(rejects("-0", std::int64_t{}));
  EXPECT_TRUE(rejects("18446744073709551616", std::uint64_t{}));
  EXPECT_TRUE(rejects("true", int{}));
  EXPECT_FALSE(rejects("18446744073709551615", std::uint64_t{}));
  EXPECT_FALSE(rejects("-9223372036854775808", std::int64_t{}));
}

TEST(StrictJson, AllowsNullOnlyWhenRequested) {
  expect_invalid(parse_strict_json(R"({"a":null})"));
  const auto doc = parse_strict_json(R"({"a":null,"b":[1,null]})", /*allow_null=*/true);
  ASSERT_TRUE(doc.has_value());
  EXPECT_TRUE(doc->at("a").is_null());
  expect_invalid(parse_strict_json("null", /*allow_null=*/true));
  expect_invalid(parse_strict_json(R"({"a":null,"a":1})", /*allow_null=*/true));
}

TEST(JsonFields, PreservesNegativeZeroForDouble) {
  const auto doc = parse_strict_json(R"({"nz_int":-0,"nz_flt":-0.0,"pz_int":0,"pz_flt":0.0})");
  ASSERT_TRUE(doc.has_value());
  double nz_int = 0.0;
  double nz_flt = 0.0;
  double pz_int = -1.0;
  double pz_flt = -1.0;
  ASSERT_TRUE(JsonFields(*doc)
                  .required("nz_int", nz_int)
                  .required("nz_flt", nz_flt)
                  .required("pz_int", pz_int)
                  .required("pz_flt", pz_flt)
                  .finish()
                  .has_value());
  EXPECT_EQ(nz_int, 0.0);
  EXPECT_TRUE(std::signbit(nz_int));
  EXPECT_EQ(nz_flt, 0.0);
  EXPECT_TRUE(std::signbit(nz_flt));
  EXPECT_EQ(pz_int, 0.0);
  EXPECT_FALSE(std::signbit(pz_int));
  EXPECT_EQ(pz_flt, 0.0);
  EXPECT_FALSE(std::signbit(pz_flt));
}

}  // namespace
}  // namespace tiering
