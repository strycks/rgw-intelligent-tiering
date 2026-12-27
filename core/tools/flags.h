// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once
#include <chrono>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>

#include "tiering/error.h"

namespace tiering::tools {
struct Flag {
  std::string value;
  std::string help;
  std::string type = "string";
  std::optional<std::int64_t> integer{};  // Set only for an explicitly supplied integer.
};

using Flags = std::map<std::string, Flag>;
// Returns an exit code for help and usage errors.
std::optional<int> parse_flags(int argc, char** argv, Flags& flags);
std::optional<int> parse_flags(int argc, char** argv, Flags& flags,
                               std::chrono::nanoseconds& timeout);
// Returns an error for help ("flag: help requested") and usage errors, matching Go's
// flag.ContinueOnError.
Result<void> parse_flags_checked(int argc, char** argv, Flags& flags);
std::optional<std::chrono::nanoseconds> parse_duration(std::string_view value);
std::string duration_text(std::chrono::nanoseconds value);
}  // namespace tiering::tools
