// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once
#include <chrono>
#include <map>
#include <optional>
#include <string>
#include <string_view>

namespace tiering::tools {
struct Flag {
  std::string value;
  std::string help;
  std::string type = "string";
};
using Flags = std::map<std::string, Flag>;
// Returns an exit code for help and usage errors.
std::optional<int> parse_flags(int argc, char** argv, Flags& flags);
std::optional<int> parse_flags(int argc, char** argv, Flags& flags,
                               std::chrono::nanoseconds& timeout);
std::optional<std::chrono::nanoseconds> parse_duration(std::string_view value);
std::string duration_text(std::chrono::nanoseconds value);
}  // namespace tiering::tools
