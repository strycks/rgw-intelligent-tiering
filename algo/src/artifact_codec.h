// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <sys/types.h>

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <format>
#include <functional>
#include <map>
#include <nlohmann/json.hpp>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "tiering/algo/artifact.h"
#include "tiering/error.h"
#include "tiering/go_json.h"
#include "tiering/strict_json.h"

namespace tiering::algo::artifact_detail {

// Injectable POSIX operations for deterministic atomic-write failure tests.
struct AtomicWriteOps {
  ssize_t (*write_fn)(int fd, const void* buf, std::size_t count) = nullptr;
  int (*close_fn)(int fd) = nullptr;
  int (*rename_fn)(const char* old_path, const char* new_path) = nullptr;
};

Result<void> mkdir_all(const std::filesystem::path& path);

Result<void> write_file_atomic(const std::filesystem::path& path, std::string_view data,
                               const AtomicWriteOps& ops = {}, mode_t mode = 0600);

std::string go_format_float_g(double value);

using json_detail::IsStringMap;
using json_detail::IsVector;

template <typename T>
struct IsScalar : std::bool_constant<std::is_same_v<T, bool> || std::is_integral_v<T> ||
                                     std::is_same_v<T, double> || std::is_same_v<T, std::string>> {
};

// Described once per struct in artifact_schema.cc; used for both encoding and decoding so field
// names, order and nullability cannot drift apart.
template <typename Visitor, typename T>
void describe(Visitor& v, T& value);

class JsonEncoder {
 public:
  template <typename T>
  void field(std::string_view key, const T& value) {
    fields_.emplace_back(std::string(key), encode_value(value));
  }

  template <typename T>
  void nullable(std::string_view key, const std::optional<T>& value) {
    if (!value.has_value()) {
      fields_.emplace_back(std::string(key), GoJson(nullptr));
      return;
    }
    fields_.emplace_back(std::string(key), encode_value(*value));
  }

  void raw_json(std::string_view key, const std::string& value);

  const std::optional<Error>& error() const noexcept { return error_; }

  GoJson finish() { return GoJson::object(std::move(fields_)); }

 private:
  template <typename T>
  static GoJson encode_value(const T& value) {
    if constexpr (std::is_same_v<T, bool> || std::is_same_v<T, std::string> ||
                  std::is_same_v<T, double>) {
      return GoJson(value);
    } else if constexpr (std::is_signed_v<T>) {
      return GoJson(static_cast<std::int64_t>(value));
    } else if constexpr (std::is_unsigned_v<T>) {
      return GoJson(static_cast<std::uint64_t>(value));
    } else if constexpr (IsVector<T>::value) {
      GoJson::Array items;
      items.reserve(value.size());
      for (const auto& item : value) {
        items.push_back(encode_value(item));
      }
      return GoJson::array(std::move(items));
    } else if constexpr (IsStringMap<T>::value) {
      // std::map orders keys lexicographically by unsigned byte value, matching Go's encoding/json.
      GoJson::Object entries;
      entries.reserve(value.size());
      for (const auto& [k, v] : value) {
        entries.emplace_back(k, encode_value(v));
      }
      return GoJson::object(std::move(entries));
    } else {
      JsonEncoder nested;
      describe(nested, const_cast<T&>(value));
      return nested.finish();
    }
  }

  GoJson::Object fields_;
  std::optional<Error> error_;
};

class JsonDecoder {
 public:
  explicit JsonDecoder(const nlohmann::json& object, std::string path = {})
      : object_(object), path_(std::move(path)) {}

  template <typename T>
  void field(std::string_view key, T& out) {
    const nlohmann::json* raw = take(key);
    if (raw == nullptr) {
      reject(key, "is missing");
      return;
    }
    if (raw->is_null()) {
      reject(key, "cannot be null");
      return;
    }
    if (!error_) {
      if (auto res = decode_value(*raw, full_name(key), out); !res) {
        error_ = res.error();
      }
    }
  }

  template <typename T>
  void nullable(std::string_view key, std::optional<T>& out) {
    const nlohmann::json* raw = take(key);
    if (raw == nullptr) {
      reject(key, "is missing");
      return;
    }
    if (raw->is_null()) {
      out.reset();
      return;
    }
    if (!error_) {
      T inner{};
      if (auto res = decode_value(*raw, full_name(key), inner); !res) {
        error_ = res.error();
        return;
      }
      out = std::move(inner);
    }
  }

  void raw_json(std::string_view key, std::string& out) {
    const nlohmann::json* raw = take(key);
    if (raw == nullptr) {
      reject(key, "is missing");
      return;
    }
    if (raw->is_null()) {
      reject(key, "cannot be null");
      return;
    }
    if (!error_) {
      out = raw->dump();
    }
  }

  Result<void> finish() const {
    if (error_) {
      return std::unexpected(*error_);
    }
    for (const auto& [name, val] : object_.items()) {
      (void)val;
      if (!known_.contains(name)) {
        return fail(ErrorKind::kInvalid, std::format("unknown field \"{}\"", full_name(name)));
      }
    }
    return {};
  }

 private:
  const nlohmann::json* take(std::string_view key) {
    const auto it = object_.find(std::string(key));
    known_.emplace(key);
    return it == object_.end() ? nullptr : &*it;
  }

  void reject(std::string_view key, std::string_view problem) {
    if (!error_) {
      error_ = Error{.kind = ErrorKind::kInvalid,
                     .message = std::format("field \"{}\" {}", full_name(key), problem)};
    }
  }

  std::string full_name(std::string_view key) const {
    return path_.empty() ? std::string(key) : std::format("{}.{}", path_, key);
  }

  template <typename T>
  static Result<void> decode_value(const nlohmann::json& raw, const std::string& path, T& out) {
    if constexpr (IsScalar<T>::value) {
      if (!json_detail::convert(raw, out)) {
        return fail(ErrorKind::kInvalid, std::format("field \"{}\" has a wrong type", path));
      }
      return {};
    } else if constexpr (IsVector<T>::value) {
      if (!raw.is_array()) {
        return fail(ErrorKind::kInvalid, std::format("field \"{}\" has a wrong type", path));
      }
      T items;
      items.reserve(raw.size());
      for (std::size_t i = 0; i < raw.size(); ++i) {
        const std::string elem_path = std::format("{}[{}]", path, i);
        if (raw[i].is_null()) {
          return fail(ErrorKind::kInvalid, std::format("field \"{}\" cannot be null", elem_path));
        }
        typename T::value_type item{};
        if (auto res = decode_value(raw[i], elem_path, item); !res) {
          return res;
        }
        items.push_back(std::move(item));
      }
      out = std::move(items);
      return {};
    } else if constexpr (IsStringMap<T>::value) {
      if (!raw.is_object()) {
        return fail(ErrorKind::kInvalid, std::format("field \"{}\" has a wrong type", path));
      }
      T items;
      for (const auto& [k, v] : raw.items()) {
        const std::string elem_path = std::format("{}[{}]", path, k);
        if (v.is_null()) {
          return fail(ErrorKind::kInvalid, std::format("field \"{}\" cannot be null", elem_path));
        }
        typename T::mapped_type item{};
        if (auto res = decode_value(v, elem_path, item); !res) {
          return res;
        }
        items.emplace(k, std::move(item));
      }
      out = std::move(items);
      return {};
    } else {
      if (!raw.is_object()) {
        return fail(ErrorKind::kInvalid, std::format("field \"{}\" has a wrong type", path));
      }
      JsonDecoder nested(raw, path);
      describe(nested, out);
      return nested.finish();
    }
  }

  const nlohmann::json& object_;
  std::string path_;
  std::set<std::string, std::less<>> known_;
  std::optional<Error> error_;
};

// Validation helpers shared across artifact types in artifact_validate.cc.
Result<void> validate_category(const Category& category, std::string_view prefix);
Result<std::size_t> validate_tiers_and_initial(const std::vector<std::string>& tiers,
                                               std::string_view initial_tier,
                                               std::string_view prefix);
Result<void> validate_windows(const OPTWindows& windows, std::string_view prefix);
Result<void> validate_candidate_a(const CandidateA& candidate, std::size_t tier_count,
                                  std::string_view prefix);
Result<void> validate_candidate_b(const CandidateB& candidate, std::size_t tier_count,
                                  std::string_view prefix);

}  // namespace tiering::algo::artifact_detail
