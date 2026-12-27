// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <cstdint>
#include <map>
#include <nlohmann/json.hpp>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "tiering/error.h"

// Reads configuration files so that a typing mistake stops the program instead of silently leaving
// a default in place.
namespace tiering {

// Parses exactly one JSON object. Trailing data and duplicate keys are errors. Null values are
// errors too unless `allow_null` is true; the caller then checks which fields may be null.
Result<nlohmann::json> parse_strict_json(std::string_view text, bool allow_null = false);

namespace json_detail {

template <typename T>
struct IsOptional : std::false_type {};

template <typename T>
struct IsOptional<std::optional<T>> : std::true_type {};

template <typename T>
struct IsVector : std::false_type {};

template <typename T>
struct IsVector<std::vector<T>> : std::true_type {};

template <typename T>
struct IsStringMap : std::false_type {};

template <typename T>
struct IsStringMap<std::map<std::string, T>> : std::true_type {};

// Integers must be written without a fraction or exponent and must fit into T.
template <typename T>
bool convert(const nlohmann::json& value, T& out) {
  if constexpr (std::is_same_v<T, nlohmann::json>) {
    if (!value.is_object()) {
      return false;
    }
    out = value;
  } else if constexpr (std::is_same_v<T, bool>) {
    if (!value.is_boolean()) {
      return false;
    }
    out = value.get<bool>();
  } else if constexpr (std::is_same_v<T, std::string>) {
    if (!value.is_string()) {
      return false;
    }
    out = value.get<std::string>();
  } else if constexpr (std::is_integral_v<T>) {
    if (value.is_number_unsigned()) {
      const auto number = value.get<std::uint64_t>();
      if (!std::in_range<T>(number)) {
        return false;
      }
      out = static_cast<T>(number);
    } else if (value.is_number_integer()) {
      if constexpr (std::is_unsigned_v<T>) {
        // nlohmann::json stores -0 as number_integer(0) and 0 as number_unsigned(0).
        return false;
      } else {
        const auto number = value.get<std::int64_t>();
        if (!std::in_range<T>(number)) {
          return false;
        }
        out = static_cast<T>(number);
      }
    } else {
      return false;
    }
  } else if constexpr (std::is_same_v<T, double>) {
    if (!value.is_number()) {
      return false;
    }
    // nlohmann::json stores -0 as signed integer 0 and +0 as unsigned integer 0, and
    // is_number_integer() is true for both.
    if (value.is_number_integer() && !value.is_number_unsigned() &&
        value.get<std::int64_t>() == 0) {
      out = -0.0;
    } else {
      out = value.get<double>();
    }
  } else if constexpr (IsOptional<T>::value) {
    typename T::value_type inner{};
    if (!convert(value, inner)) {
      return false;
    }
    out = std::move(inner);
  } else if constexpr (IsVector<T>::value) {
    if (!value.is_array()) {
      return false;
    }
    T items;
    for (const auto& element : value) {
      typename T::value_type item{};
      if (!convert(element, item)) {
        return false;
      }
      items.push_back(std::move(item));
    }
    out = std::move(items);
  } else {
    static_assert(IsStringMap<T>::value, "unsupported field type");
    if (!value.is_object()) {
      return false;
    }
    T items;
    for (const auto& [name, element] : value.items()) {
      typename T::mapped_type item{};
      if (!convert(element, item)) {
        return false;
      }
      items.emplace(name, std::move(item));
    }
    out = std::move(items);
  }
  return true;
}

}  // namespace json_detail

// Copies the fields of one object into variables. Ask for every field the format has, then call
// finish(), which reports the first problem or a field that nobody asked for.
//
// Supported types: bool, integers, double, std::string, nlohmann::json for a nested object, and
// std::optional, std::vector and std::map<std::string, ...> of these.
class JsonFields {
 public:
  // `object` must outlive the reader. `path` is the prefix for names in messages, such as "policy".
  explicit JsonFields(const nlohmann::json& object, std::string path = {});

  // Leaves `out` unchanged when the field is absent, so that it can hold the default.
  template <typename T>
  JsonFields& optional(std::string_view key, T& out) {
    const nlohmann::json* value = take(key);
    if (value != nullptr && !json_detail::convert(*value, out)) {
      reject(key, "has a wrong type");
    }
    return *this;
  }

  template <typename T>
  JsonFields& required(std::string_view key, T& out) {
    if (!object_.contains(std::string(key))) {
      reject(key, "is missing");
    }
    return optional(key, out);
  }

  Result<void> finish() const;

 private:
  const nlohmann::json* take(std::string_view key);
  void reject(std::string_view key, std::string_view problem);
  std::string full_name(std::string_view key) const;

  const nlohmann::json& object_;
  std::string path_;
  std::set<std::string, std::less<>> known_;
  std::optional<Error> error_;
};

}  // namespace tiering
