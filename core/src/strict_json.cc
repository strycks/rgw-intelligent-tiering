// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/strict_json.h"

#include <expected>
#include <format>
#include <nlohmann/json.hpp>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tiering/error.h"

namespace tiering {

Result<nlohmann::json> parse_strict_json(std::string_view text) {
  using Event = nlohmann::json::parse_event_t;
  std::vector<std::set<std::string>> open_objects;
  std::string last_key;
  std::string problem;
  const auto check = [&](int /*depth*/, Event event, nlohmann::json& parsed) {
    if (event == Event::object_start) {
      open_objects.emplace_back();
    } else if (event == Event::object_end) {
      open_objects.pop_back();
    } else if (event == Event::key) {
      last_key = parsed.get<std::string>();
      if (!open_objects.back().insert(last_key).second && problem.empty()) {
        problem = std::format("duplicate field \"{}\"", last_key);
      }
    } else if (event == Event::value && parsed.is_null() && problem.empty()) {
      problem = last_key.empty() ? "null is not allowed"
                                 : std::format("null is not allowed in field \"{}\"", last_key);
    }
    return true;
  };

  try {
    nlohmann::json document = nlohmann::json::parse(text, check);
    if (!problem.empty()) {
      return fail(ErrorKind::kInvalid, std::move(problem));
    }
    if (!document.is_object()) {
      return fail(ErrorKind::kInvalid, "the document must be a JSON object");
    }
    return document;
  } catch (const nlohmann::json::exception& error) {
    return fail(ErrorKind::kInvalid, std::format("invalid JSON: {}", error.what()));
  }
}

JsonFields::JsonFields(const nlohmann::json& object, std::string path)
    : object_(object), path_(std::move(path)) {}

const nlohmann::json* JsonFields::take(std::string_view key) {
  const auto field = object_.find(std::string(key));
  known_.emplace(key);
  return field == object_.end() ? nullptr : &*field;
}

void JsonFields::reject(std::string_view key, std::string_view problem) {
  if (error_) {
    return;
  }
  error_ = Error{.kind = ErrorKind::kInvalid,
                 .message = std::format("field \"{}\" {}", full_name(key), problem)};
}

std::string JsonFields::full_name(std::string_view key) const {
  return path_.empty() ? std::string(key) : std::format("{}.{}", path_, key);
}

Result<void> JsonFields::finish() const {
  if (error_) {
    return std::unexpected(*error_);
  }
  for (const auto& [name, value] : object_.items()) {
    if (!known_.contains(name)) {
      return fail(ErrorKind::kInvalid, std::format("unknown field \"{}\"", full_name(name)));
    }
  }
  return {};
}

}  // namespace tiering
