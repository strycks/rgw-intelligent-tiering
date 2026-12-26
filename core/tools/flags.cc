// SPDX-License-Identifier: LGPL-2.1-or-later
#include "flags.h"

#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "tiering/error.h"
namespace tiering::tools {
using namespace std::chrono;
namespace {
constexpr std::uint64_t kMaxDurationMag = std::uint64_t{1} << 63;

bool leading_int(std::string_view& s, std::uint64_t& out) {
  std::uint64_t x = 0;
  std::size_t i = 0;
  for (; i < s.size(); ++i) {
    char c = s[i];
    if (c < '0' || c > '9') {
      break;
    }
    if (x > kMaxDurationMag / 10) {
      return false;
    }
    x = x * 10 + static_cast<std::uint64_t>(c - '0');
    if (x > kMaxDurationMag) {
      return false;
    }
  }
  s.remove_prefix(i);
  out = x;
  return true;
}

void leading_fraction(std::string_view& s, std::uint64_t& out, double& scale) {
  std::uint64_t x = 0;
  scale = 1;
  bool overflow = false;
  std::size_t i = 0;
  for (; i < s.size(); ++i) {
    char c = s[i];
    if (c < '0' || c > '9') {
      break;
    }
    if (overflow) {
      continue;
    }
    if (x > (kMaxDurationMag - 1) / 10) {
      overflow = true;
      continue;
    }
    std::uint64_t y = x * 10 + static_cast<std::uint64_t>(c - '0');
    if (y > kMaxDurationMag) {
      overflow = true;
      continue;
    }
    x = y;
    scale *= 10;
  }
  s.remove_prefix(i);
  out = x;
}

std::optional<std::uint64_t> unit_ns(std::string_view unit) {
  if (unit == "ns") {
    return 1ULL;
  }
  if (unit == "us" || unit == "µs" || unit == "μs") {
    return 1000ULL;
  }
  if (unit == "ms") {
    return 1000000ULL;
  }
  if (unit == "s") {
    return 1000000000ULL;
  }
  if (unit == "m") {
    return 60000000000ULL;
  }
  if (unit == "h") {
    return 3600000000000ULL;
  }
  return {};
}
}  // namespace

std::optional<nanoseconds> parse_duration(std::string_view value) {
  bool negative = false;
  if (value.starts_with('-') || value.starts_with('+')) {
    negative = value.starts_with('-');
    value.remove_prefix(1);
  }
  if (value == "0") {
    return 0ns;
  }
  if (value.empty()) {
    return {};
  }
  std::uint64_t d = 0;
  while (!value.empty()) {
    if (value[0] != '.' && (value[0] < '0' || value[0] > '9')) {
      return {};
    }
    std::uint64_t v = 0;
    std::uint64_t f = 0;
    double scale = 1;
    std::size_t pl = value.size();
    if (!leading_int(value, v)) {
      return {};
    }
    bool pre = pl != value.size();
    bool post = false;
    if (value.starts_with('.')) {
      value.remove_prefix(1);
      pl = value.size();
      leading_fraction(value, f, scale);
      post = pl != value.size();
    }
    if (!pre && !post) {
      return {};
    }
    auto end = value.find_first_of("0123456789.");
    if (end == 0) {
      return {};
    }
    auto unit_name = value.substr(0, end);
    auto unit_opt = unit_ns(unit_name);
    if (!unit_opt) {
      return {};
    }
    value.remove_prefix(unit_name.size());
    std::uint64_t unit = *unit_opt;
    if (v > kMaxDurationMag / unit) {
      return {};
    }
    v *= unit;
    if (f > 0) {
      v += static_cast<std::uint64_t>(static_cast<double>(f) * (static_cast<double>(unit) / scale));
      if (v > kMaxDurationMag) {
        return {};
      }
    }
    d += v;
    if (d > kMaxDurationMag) {
      return {};
    }
  }
  if (negative) {
    return d == kMaxDurationMag ? nanoseconds::min() : -nanoseconds(d);
  }
  if (d > kMaxDurationMag - 1) {
    return {};
  }
  return nanoseconds(d);
}
std::string duration_text(nanoseconds value) {
  if (value == 0ns) {
    return "0s";
  }
  auto n = static_cast<std::uint64_t>(value.count());
  std::string out;
  if (value < 0ns) {
    out = "-";
    n = 0 - n;
  }
  if (n < 1000) {
    return out + std::to_string(n) + "ns";
  }
  if (n >= 60000000000ULL) {
    if (n >= 3600000000000ULL) {
      out += std::to_string(n / 3600000000000ULL) + "h";
    }
    out += std::to_string(n / 60000000000ULL % 60) + "m";
    n %= 60000000000ULL;
  } else if (n < 1000000000) {
    auto text = n < 1000000 ? std::format("{}.{:03}", n / 1000, n % 1000)
                            : std::format("{}.{:06}", n / 1000000, n % 1000000);
    while (text.back() == '0') {
      text.pop_back();
    }
    if (text.back() == '.') {
      text.pop_back();
    }
    return out + text + (n < 1000000 ? "µs" : "ms");
  }
  auto text = std::format("{}.{:09}", n / 1000000000, n % 1000000000);
  while (text.back() == '0') {
    text.pop_back();
  }
  if (text.back() == '.') {
    text.pop_back();
  }
  return out + text + "s";
}
namespace {
Result<void> parse_args(int argc, char** argv, Flags& flags, nanoseconds* timeout) {
  const auto defaults = flags;
  auto usage = [&]() {
    std::cerr << "Usage of " << argv[0] << ":\n";
    for (const auto& [name, f] : defaults) {
      std::cerr << "  -" << name;
      if (!f.type.empty()) {
        std::cerr << " " << f.type;
      }
      std::cerr << "\n    \t" << f.help;
      if (!f.value.empty()) {
        auto quote = f.type == "string" ? "\"" : "";
        std::cerr << " (default " << quote << f.value << quote << ")";
      }
      std::cerr << "\n";
    }
  };
  for (int i = 1; i < argc; ++i) {
    std::string arg = argv[i];
    if (!arg.starts_with('-') || arg == "-" || arg == "--") {
      break;
    }
    const std::string orig = arg;
    arg.erase(0, arg.starts_with("--") ? 2 : 1);
    if (arg.empty() || arg[0] == '-' || arg[0] == '=') {
      std::string msg = "bad flag syntax: " + orig;
      std::cerr << msg << "\n";
      usage();
      return fail(ErrorKind::kInvalid, std::move(msg), 2);
    }
    auto eq = arg.find('=');
    auto name = arg.substr(0, eq);
    if (name == "help" || name == "h") {
      usage();
      return fail(ErrorKind::kInvalid, "flag: help requested", 0);
    }
    if (!flags.contains(name)) {
      std::string msg = "flag provided but not defined: -" + name;
      std::cerr << msg << "\n";
      usage();
      return fail(ErrorKind::kInvalid, std::move(msg), 2);
    }
    auto& f = flags.at(name);
    if (eq != arg.npos) {
      f.value = arg.substr(eq + 1);
    } else if (f.type.empty()) {
      f.value = "true";
    } else if (++i < argc) {
      f.value = argv[i];
    } else {
      std::string msg = "flag needs an argument: -" + name;
      std::cerr << msg << "\n";
      usage();
      return fail(ErrorKind::kInvalid, std::move(msg), 2);
    }
    if (timeout != nullptr && name == "timeout") {
      auto parsed = parse_duration(f.value);
      if (!parsed) {
        std::string msg = "invalid value \"" + f.value + "\" for flag -timeout: parse error";
        std::cerr << msg << "\n";
        usage();
        return fail(ErrorKind::kInvalid, std::move(msg), 2);
      }
      *timeout = *parsed;
    }
    if (f.type == "int") {
      char* end = nullptr;
      errno = 0;
      const bool has_space =
          !f.value.empty() && std::isspace(static_cast<unsigned char>(f.value.front())) != 0;
      (void)std::strtol(f.value.c_str(), &end, 0);
      if (has_space || errno != 0 || f.value.empty() || *end != '\0') {
        std::string msg = "invalid value \"" + f.value + "\" for flag -" + name + ": parse error";
        std::cerr << msg << "\n";
        usage();
        return fail(ErrorKind::kInvalid, std::move(msg), 2);
      }
    }
    if (f.type.empty()) {
      if (f.value == "1" || f.value == "t" || f.value == "T" || f.value == "true" ||
          f.value == "True" || f.value == "TRUE") {
        f.value = "true";
      } else if (f.value == "0" || f.value == "f" || f.value == "F" || f.value == "false" ||
                 f.value == "False" || f.value == "FALSE") {
        f.value = "false";
      } else {
        std::string msg =
            "invalid boolean value \"" + f.value + "\" for -" + name + ": parse error";
        std::cerr << msg << "\n";
        usage();
        return fail(ErrorKind::kInvalid, std::move(msg), 2);
      }
    }
  }
  return {};
}
}  // namespace

Result<void> parse_flags_checked(int argc, char** argv, Flags& flags) {
  return parse_args(argc, argv, flags, nullptr);
}

std::optional<int> parse_flags(int argc, char** argv, Flags& flags) {
  if (auto res = parse_args(argc, argv, flags, nullptr); !res) {
    return res.error().code;
  }
  return {};
}

std::optional<int> parse_flags(int argc, char** argv, Flags& flags, nanoseconds& timeout) {
  flags.emplace("socket",
                Flag{"/run/rgw-tiering/transition.sock", "Path to daemon Unix domain socket"});
  flags.emplace("timeout", Flag{duration_text(timeout),
                                flags.contains("input") ? "Timeout per operation attempt"
                                                        : "Operation timeout",
                                "duration"});
  if (auto res = parse_args(argc, argv, flags, &timeout); !res) {
    return res.error().code;
  }
  return {};
}
}  // namespace tiering::tools
