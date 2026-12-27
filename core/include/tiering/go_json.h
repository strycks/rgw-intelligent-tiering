// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "tiering/error.h"

namespace tiering {

// Represents a JSON value with ordered object keys so serialization matches Go's encoding/json.
struct GoJson {
  using Array = std::vector<GoJson>;
  using Object = std::vector<std::pair<std::string, GoJson>>;
  using Storage = std::variant<std::nullptr_t, bool, std::int64_t, std::uint64_t, double,
                               std::string, Array, Object>;

  Storage value = nullptr;

  GoJson() = default;

  GoJson(std::nullptr_t) : value(nullptr) {}

  GoJson(bool v) : value(v) {}

  GoJson(std::int64_t v) : value(v) {}

  GoJson(std::uint64_t v) : value(v) {}

  GoJson(int v) : value(static_cast<std::int64_t>(v)) {}

  GoJson(double v) : value(v) {}

  GoJson(std::string v) : value(std::move(v)) {}

  GoJson(std::string_view v) : value(std::string(v)) {}

  GoJson(const char* v) : value(std::string(v)) {}

  GoJson(Array v) : value(std::move(v)) {}

  GoJson(Object v) : value(std::move(v)) {}

  static GoJson array(Array items) { return GoJson(std::move(items)); }

  static GoJson object(Object fields) { return GoJson(std::move(fields)); }
};

// Appends a finite double formatted as Go's encoding/json writes it: shortest round-trip form,
// scientific notation below 1e-6 (excluding 0) and from 1e21, with single-digit negative
// exponents unpadded. Returns ErrorKind::kInvalid for NaN or infinity.
Result<void> go_json_append_number(std::string& out, double value);

// Formats a finite double identically to go_json_append_number.
Result<std::string> go_json_format_number(double value);

// Appends a quoted JSON string using Go's encoding/json escaping rules (including U+2028, U+2029,
// invalid UTF-8 replaced byte-by-byte with U+FFFD, and optional HTML escaping for <, >, &).
void go_json_append_string(std::string& out, std::string_view value, bool escape_html = true);

// Serializes a GoJson value compactly or with two-space indentation matching Go's
// json.Marshal / json.MarshalIndent("", "  "). Object keys stay in insertion order.
Result<std::string> go_json_dump(const GoJson& value, bool indent = false, bool escape_html = true);

}  // namespace tiering
