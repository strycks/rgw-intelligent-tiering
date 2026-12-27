// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/strict_json.h"

#include <cstddef>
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

Result<nlohmann::json> parse_strict_json(std::string_view text, bool allow_null) {
  using Event = nlohmann::json::parse_event_t;

  struct Frame {
    bool is_object = false;
    bool has_key = false;
    std::string key;
    std::set<std::string> keys;
    std::size_t index = 0;
  };

  std::vector<Frame> stack;
  std::string problem;

  const auto current_path = [&]() {
    std::string path;
    bool has_segment = false;
    for (const auto& frame : stack) {
      if (frame.is_object) {
        if (frame.has_key) {
          if (has_segment) {
            path += '.';
          }
          path += frame.key;
          has_segment = true;
        }
      } else {
        path += std::format("[{}]", frame.index);
        has_segment = true;
      }
    }
    return path;
  };

  const auto advance_parent_array = [&]() {
    if (!stack.empty() && !stack.back().is_object) {
      ++stack.back().index;
    }
  };

  const auto check = [&](int /*depth*/, Event event, nlohmann::json& parsed) {
    if (event == Event::object_start || event == Event::array_start) {
      stack.push_back(Frame{
          .is_object = event == Event::object_start,
          .has_key = false,
          .key = {},
          .keys = {},
          .index = 0,
      });
    } else if (event == Event::object_end || event == Event::array_end) {
      stack.pop_back();
      advance_parent_array();
    } else if (event == Event::key) {
      auto& frame = stack.back();
      frame.key = parsed.get<std::string>();
      frame.has_key = true;
      if (!frame.keys.insert(frame.key).second && problem.empty()) {
        problem = std::format("duplicate field \"{}\"", current_path());
      }
    } else if (event == Event::value) {
      if (!allow_null && parsed.is_null() && problem.empty()) {
        problem = stack.empty()
                      ? "null is not allowed"
                      : std::format("null is not allowed in field \"{}\"", current_path());
      }
      advance_parent_array();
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
