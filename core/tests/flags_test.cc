// SPDX-License-Identifier: LGPL-2.1-or-later
#include "flags.h"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "tiering/file_io.h"

namespace tiering::tools {
namespace {

struct Captured {
  std::optional<int> status;
  std::string err_text;
};

Captured call_parse(std::vector<std::string> args, Flags& flags) {
  std::vector<char*> argv;
  argv.reserve(args.size());
  for (auto& s : args) {
    argv.push_back(s.data());
  }
  testing::internal::CaptureStderr();
  const auto status = parse_flags(static_cast<int>(argv.size()), argv.data(), flags);
  return {.status = status, .err_text = testing::internal::GetCapturedStderr()};
}

Captured call_parse_timeout(std::vector<std::string> args, Flags& flags,
                            std::chrono::nanoseconds& timeout) {
  std::vector<char*> argv;
  argv.reserve(args.size());
  for (auto& s : args) {
    argv.push_back(s.data());
  }
  testing::internal::CaptureStderr();
  const auto status = parse_flags(static_cast<int>(argv.size()), argv.data(), flags, timeout);
  return {.status = status, .err_text = testing::internal::GetCapturedStderr()};
}

TEST(Flags, ParsesIntegerBasesSignsAndDigitSeparators) {
  auto check = [](const std::string& text, int expected) {
    Flags flags{{"day", {"-1", "day", "int"}}};
    ASSERT_FALSE(call_parse({"tool", "--day", text}, flags).status) << text;
    EXPECT_EQ(flags.at("day").integer, expected) << text;
  };
  check("0x10", 16);
  check("0o7", 7);
  check("0b10", 2);
  check("010", 8);
  check("0_7", 7);
  check("1_000", 1000);
  check("+60", 60);
  check("-0", 0);
}

TEST(Flags, RejectsInvalidIntegerDigitsAndSeparators) {
  for (auto text : {"08", "1__0", "1_", "0x"}) {
    Flags flags{{"day", {"-1", "day", "int"}}};
    EXPECT_EQ(call_parse({"tool", "--day", text}, flags).status, 2) << text;
    EXPECT_FALSE(flags.at("day").integer);
  }
}

TEST(Flags, UsageMatchesGoGolden) {
  const auto golden =
      read_file(std::filesystem::path(TIERING_CORE_FIXTURE_DIR) / "go_flags_usage_golden.txt");
  ASSERT_TRUE(golden.has_value()) << golden.error().message;

  Flags flags{
      {"config", {"", "path to synthetic trace config JSON"}},
      {"out-dir", {"", "output directory for generated trace files"}},
  };
  std::vector<std::string> args{"gen", "--help"};
  std::vector<char*> argv{args[0].data(), args[1].data()};
  testing::internal::CaptureStderr();
  const auto res = parse_flags_checked(2, argv.data(), flags);
  const std::string stderr_text = testing::internal::GetCapturedStderr();
  ASSERT_FALSE(res.has_value());
  EXPECT_EQ(res.error().message, "flag: help requested");
  EXPECT_EQ(stderr_text, *golden);
}

TEST(Flags, RejectsLeadingEqualsSyntaxInBothOverloads) {
  for (const std::string bad : {"-=x", "--=x"}) {
    Flags plain{{"config", {"", "cfg"}}};
    const auto r1 = call_parse({"tool", bad}, plain);
    ASSERT_TRUE(r1.status.has_value());
    EXPECT_EQ(r1.status, 2);
    EXPECT_NE(r1.err_text.find("bad flag syntax: " + bad + "\n"), std::string::npos) << r1.err_text;

    Flags with_timeout{{"input", {"", "in"}}};
    std::chrono::nanoseconds timeout = std::chrono::seconds(5);
    const auto r2 = call_parse_timeout({"tool", bad}, with_timeout, timeout);
    ASSERT_TRUE(r2.status.has_value());
    EXPECT_EQ(r2.status, 2);
    EXPECT_NE(r2.err_text.find("bad flag syntax: " + bad + "\n"), std::string::npos) << r2.err_text;
  }
}

}  // namespace
}  // namespace tiering::tools
