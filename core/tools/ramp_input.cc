// SPDX-License-Identifier: LGPL-2.1-or-later
#include <cstddef>
#include <istream>
#include <map>
#include <nlohmann/json.hpp>
#include <sstream>
#include <string>
#include <utility>

#include "flags.h"
#include "ramp.h"
#include "tiering/error.h"
#include "tiering/storage_key.h"
#include "tiering/transition.h"

namespace tiering::tools {
namespace {
Result<TransitionRequest> parse_item(const std::string& line) {
  std::istringstream stream(line);
  nlohmann::json object;
  try {
    stream >> object;
  } catch (const nlohmann::json::exception& error) {
    return fail(ErrorKind::kInvalid, error.what());
  }
  if (!(stream >> std::ws).eof()) {
    return fail(ErrorKind::kInvalid, "unexpected extra token after JSON object");
  }
  if (!object.is_object()) {
    return fail(ErrorKind::kInvalid, "expected JSON object");
  }
  TransitionRequest request;
  std::string name, version;
  std::map<std::string, std::string*> fields = {{"bucket", &request.bucket_name},
                                                {"bucket_id", &request.object.bucket.instance},
                                                {"tenant", &request.object.bucket.tenant},
                                                {"object", &name},
                                                {"version_id", &version},
                                                {"target", &request.target_storage_class}};
  for (const auto& [key, value] : object.items()) {
    if (!fields.contains(key)) {
      return fail(ErrorKind::kInvalid, "json: unknown field \"" + key + "\"");
    }
    if (value.is_null()) {
      continue;
    }
    if (!value.is_string()) {
      return fail(ErrorKind::kInvalid, key + " must be a string");
    }
    value.get_to(*fields.at(key));
  }
  for (const auto* key : {"bucket", "bucket_id", "object", "target"}) {
    if (fields.at(key)->empty()) {
      return fail(ErrorKind::kInvalid, std::string(key) + " is required");
    }
  }
  auto storage = build_transition_storage_key(name, version);
  if (!storage) {
    return fail(ErrorKind::kInvalid, "storage key: " + storage.error().message);
  }
  request.object.storage_key = *std::move(storage);
  return request;
}
}  // namespace

Result<Items> load_items(std::istream& input, std::size_t limit) {
  if (limit == 0) {
    return fail(ErrorKind::kInvalid, "maxLine must be at least 1");
  }
  Items items;
  std::string line;
  std::size_t number = 0;
  while (!input.eof()) {
    line.clear();
    char c{};
    while (input.get(c) && c != '\n') {
      if (line.size() >= limit && !(line.size() == limit && c == '\r')) {
        return fail(ErrorKind::kInvalid, "line " + std::to_string(number + 1) + " exceeds " +
                                             std::to_string(limit) + " bytes");
      }
      line += c;
    }
    if (input.bad() || (input.fail() && !input.eof())) {
      return fail(ErrorKind::kTransient, "read input after line " + std::to_string(number));
    }
    ++number;
    if (line.find_first_not_of(" \t\r\v\f") == line.npos) {
      continue;
    }
    auto item = parse_item(line);
    if (!item) {
      return fail(ErrorKind::kInvalid,
                  "line " + std::to_string(number) + ": " + item.error().message);
    }
    items.push_back(*std::move(item));
  }
  if (items.empty()) {
    return fail(ErrorKind::kInvalid, "no items in input");
  }
  return items;
}

Result<void> validate_flags(long concurrency, Duration timeout) {
  if (concurrency < 1 || concurrency > 4096) {
    return fail(ErrorKind::kInvalid,
                "concurrency must be between 1 and 4096, got " + std::to_string(concurrency));
  }
  if (timeout <= Duration::zero()) {
    return fail(ErrorKind::kInvalid,
                "timeout must be greater than 0, got " + duration_text(timeout));
  }
  return {};
}
}  // namespace tiering::tools
