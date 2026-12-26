// SPDX-License-Identifier: LGPL-2.1-or-later
// Serialization rules match Go's encoding/json (go1.26.6): src/encoding/json/encode.go.
#include "tiering/go_json.h"

#include <array>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <system_error>
#include <variant>

#include "tiering/error.h"

namespace tiering {
namespace {

constexpr std::string_view kHexDigits = "0123456789abcdef";

bool is_cont(std::uint8_t b) noexcept { return (b & 0xc0U) == 0x80U; }

// Returns the byte length of a valid UTF-8 sequence starting at pos, or 0 if invalid.
// Mirrors Go's unicode/utf8.DecodeRuneInString validity rules.
std::size_t valid_utf8_len(std::string_view s, std::size_t pos) noexcept {
  const std::size_t rem = s.size() - pos;
  const auto b0 = static_cast<std::uint8_t>(s[pos]);
  if (b0 < 0x80U) {
    return 1;
  }
  if (b0 >= 0xc2U && b0 <= 0xdfU) {
    if (rem >= 2 && is_cont(static_cast<std::uint8_t>(s[pos + 1]))) {
      return 2;
    }
    return 0;
  }
  if (b0 >= 0xe0U && b0 <= 0xefU) {
    if (rem < 3) {
      return 0;
    }
    const auto b1 = static_cast<std::uint8_t>(s[pos + 1]);
    const auto b2 = static_cast<std::uint8_t>(s[pos + 2]);
    if (!is_cont(b2)) {
      return 0;
    }
    if (b0 == 0xe0U) {
      return (b1 >= 0xa0U && b1 <= 0xbfU) ? 3 : 0;
    }
    if (b0 == 0xedU) {
      return (b1 >= 0x80U && b1 <= 0x9fU) ? 3 : 0;
    }
    return is_cont(b1) ? 3 : 0;
  }
  if (b0 >= 0xf0U && b0 <= 0xf4U) {
    if (rem < 4) {
      return 0;
    }
    const auto b1 = static_cast<std::uint8_t>(s[pos + 1]);
    const auto b2 = static_cast<std::uint8_t>(s[pos + 2]);
    const auto b3 = static_cast<std::uint8_t>(s[pos + 3]);
    if (!is_cont(b2) || !is_cont(b3)) {
      return 0;
    }
    if (b0 == 0xf0U) {
      return (b1 >= 0x90U && b1 <= 0xbfU) ? 4 : 0;
    }
    if (b0 == 0xf4U) {
      return (b1 >= 0x80U && b1 <= 0x8fU) ? 4 : 0;
    }
    return is_cont(b1) ? 4 : 0;
  }
  return 0;
}

void append_indent(std::string& out, std::size_t depth) {
  out.push_back('\n');
  out.append(depth * 2, ' ');
}

Result<void> dump_value(std::string& out, const GoJson& node, bool indent, bool escape_html,
                        std::size_t depth) {
  if (std::holds_alternative<std::nullptr_t>(node.value)) {
    out.append("null");
    return {};
  }
  if (const auto* b = std::get_if<bool>(&node.value)) {
    out.append(*b ? "true" : "false");
    return {};
  }
  if (const auto* i = std::get_if<std::int64_t>(&node.value)) {
    std::array<char, 32> buf{};
    const auto res = std::to_chars(buf.data(), buf.data() + buf.size(), *i);
    out.append(buf.data(), static_cast<std::size_t>(res.ptr - buf.data()));
    return {};
  }
  if (const auto* u = std::get_if<std::uint64_t>(&node.value)) {
    std::array<char, 32> buf{};
    const auto res = std::to_chars(buf.data(), buf.data() + buf.size(), *u);
    out.append(buf.data(), static_cast<std::size_t>(res.ptr - buf.data()));
    return {};
  }
  if (const auto* d = std::get_if<double>(&node.value)) {
    return go_json_append_number(out, *d);
  }
  if (const auto* s = std::get_if<std::string>(&node.value)) {
    go_json_append_string(out, *s, escape_html);
    return {};
  }
  if (const auto* arr = std::get_if<GoJson::Array>(&node.value)) {
    if (arr->empty()) {
      out.append("[]");
      return {};
    }
    out.push_back('[');
    for (std::size_t i = 0; i < arr->size(); ++i) {
      if (i > 0) {
        out.push_back(',');
      }
      if (indent) {
        append_indent(out, depth + 1);
      }
      auto res = dump_value(out, (*arr)[i], indent, escape_html, depth + 1);
      if (!res) {
        return res;
      }
    }
    if (indent) {
      append_indent(out, depth);
    }
    out.push_back(']');
    return {};
  }
  const auto& obj = std::get<GoJson::Object>(node.value);
  if (obj.empty()) {
    out.append("{}");
    return {};
  }
  out.push_back('{');
  for (std::size_t i = 0; i < obj.size(); ++i) {
    if (i > 0) {
      out.push_back(',');
    }
    if (indent) {
      append_indent(out, depth + 1);
    }
    go_json_append_string(out, obj[i].first, escape_html);
    out.push_back(':');
    if (indent) {
      out.push_back(' ');
    }
    auto res = dump_value(out, obj[i].second, indent, escape_html, depth + 1);
    if (!res) {
      return res;
    }
  }
  if (indent) {
    append_indent(out, depth);
  }
  out.push_back('}');
  return {};
}

}  // namespace

Result<void> go_json_append_number(std::string& out, double value) {
  if (std::isnan(value) || std::isinf(value)) {
    return fail(ErrorKind::kInvalid, "JSON cannot encode NaN or infinity", EINVAL);
  }
  const double abs_val = std::fabs(value);
  const bool use_exp = (abs_val != 0.0) && (abs_val < 1e-6 || abs_val >= 1e21);

  // Always extract shortest round-trip significant digits via scientific format; fixed format
  // in std::to_chars emits exact unrounded digits for large integers instead of shortest form.
  std::array<char, 64> buf{};
  const auto res =
      std::to_chars(buf.data(), buf.data() + buf.size(), value, std::chars_format::scientific);
  if (res.ec != std::errc{}) {
    return fail(ErrorKind::kInvalid, "failed to format JSON number", EINVAL);
  }
  auto n = static_cast<std::size_t>(res.ptr - buf.data());
  if (use_exp) {
    if (n >= 4 && buf[n - 4] == 'e' && buf[n - 3] == '-' && buf[n - 2] == '0') {
      // Go strips the leading zero from single-digit negative exponents (e-09 -> e-9).
      buf[n - 2] = buf[n - 1];
      --n;
    }
    out.append(buf.data(), n);
    return {};
  }

  // Convert shortest scientific form [-]<d>[.<frac>]e<±><exp> into fixed decimal form.
  std::size_t pos = 0;
  if (buf[pos] == '-') {
    out.push_back('-');
    ++pos;
  }
  const std::string_view body(buf.data() + pos, n - pos);
  const std::size_t e_pos = body.find('e');
  if (e_pos == std::string_view::npos) {
    return fail(ErrorKind::kInvalid, "unexpected scientific number format", EINVAL);
  }
  std::size_t exp_start = e_pos + 1;
  if (exp_start < body.size() && body[exp_start] == '+') {
    ++exp_start;
  }
  int exp = 0;
  const auto exp_res = std::from_chars(body.data() + exp_start, body.data() + body.size(), exp);
  if (exp_res.ec != std::errc{}) {
    return fail(ErrorKind::kInvalid, "failed to parse exponent", EINVAL);
  }

  std::array<char, 32> digits{};
  std::size_t ndigits = 0;
  for (std::size_t i = 0; i < e_pos; ++i) {
    if (body[i] != '.') {
      digits[ndigits++] = body[i];
    }
  }
  if (exp < 0) {
    out.append("0.");
    out.append(static_cast<std::size_t>(-exp - 1), '0');
    out.append(digits.data(), ndigits);
  } else {
    const auto int_digits = static_cast<std::size_t>(exp) + 1U;
    if (int_digits >= ndigits) {
      out.append(digits.data(), ndigits);
      out.append(int_digits - ndigits, '0');
    } else {
      out.append(digits.data(), int_digits);
      out.push_back('.');
      out.append(digits.data() + int_digits, ndigits - int_digits);
    }
  }
  return {};
}

Result<std::string> go_json_format_number(double value) {
  std::string out;
  auto res = go_json_append_number(out, value);
  if (!res) {
    return std::unexpected(res.error());
  }
  return out;
}

void go_json_append_string(std::string& out, std::string_view value, bool escape_html) {
  out.push_back('"');
  std::size_t start = 0;
  std::size_t i = 0;
  while (i < value.size()) {
    const auto b = static_cast<std::uint8_t>(value[i]);
    if (b < 0x80U) {
      const bool needs_escape =
          b < 0x20U || b == '"' || b == '\\' || (escape_html && (b == '<' || b == '>' || b == '&'));
      if (!needs_escape) {
        ++i;
        continue;
      }
      out.append(value.substr(start, i - start));
      switch (b) {
        case '\\':
          out.append("\\\\");
          break;
        case '"':
          out.append("\\\"");
          break;
        case '\b':
          out.append("\\b");
          break;
        case '\f':
          out.append("\\f");
          break;
        case '\n':
          out.append("\\n");
          break;
        case '\r':
          out.append("\\r");
          break;
        case '\t':
          out.append("\\t");
          break;
        default:
          out.append("\\u00");
          out.push_back(kHexDigits[b >> 4]);
          out.push_back(kHexDigits[b & 0x0fU]);
          break;
      }
      ++i;
      start = i;
      continue;
    }

    const std::size_t len = valid_utf8_len(value, i);
    if (len == 0) {
      out.append(value.substr(start, i - start));
      out.append("\\ufffd");
      ++i;
      start = i;
      continue;
    }
    if (len == 3 && static_cast<std::uint8_t>(value[i]) == 0xe2U &&
        static_cast<std::uint8_t>(value[i + 1]) == 0x80U) {
      const auto b2 = static_cast<std::uint8_t>(value[i + 2]);
      if (b2 == 0xa8U || b2 == 0xa9U) {
        out.append(value.substr(start, i - start));
        out.append(b2 == 0xa8U ? "\\u2028" : "\\u2029");
        i += 3;
        start = i;
        continue;
      }
    }
    i += len;
  }
  out.append(value.substr(start));
  out.push_back('"');
}

Result<std::string> go_json_dump(const GoJson& value, bool indent, bool escape_html) {
  std::string out;
  auto res = dump_value(out, value, indent, escape_html, 0);
  if (!res) {
    return std::unexpected(res.error());
  }
  return out;
}

}  // namespace tiering
