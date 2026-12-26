// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/storage_key.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

#include "tiering/error.h"

namespace tiering {
namespace {

bool contains_byte(std::string_view s, unsigned char target) noexcept {
  for (const char ch : s) {
    if (static_cast<unsigned char>(ch) == target) {
      return true;
    }
  }
  return false;
}

Result<void> validate_object_name(std::string_view object_name) {
  if (object_name.empty()) {
    return fail(ErrorKind::kInvalid, "object name is empty");
  }
  if (contains_byte(object_name, kStorageKeyDelimiter)) {
    return fail(ErrorKind::kInvalid, "object name contains raw 0xFF delimiter");
  }
  if (!is_valid_utf8(object_name)) {
    return fail(ErrorKind::kInvalid, "object name is not valid UTF-8");
  }
  if (contains_byte(object_name, 0x00)) {
    return fail(ErrorKind::kInvalid, "object name contains embedded NUL byte");
  }
  return {};
}

Result<ParsedStorageKey> parse_key_unbounded(std::string_view key) {
  if (key.empty()) {
    return fail(ErrorKind::kInvalid, "empty storage key");
  }

  std::size_t ff_count = 0;
  std::size_t ff_pos = 0;
  for (std::size_t i = 0; i < key.size(); ++i) {
    if (static_cast<unsigned char>(key[i]) == kStorageKeyDelimiter) {
      ++ff_count;
      ff_pos = i;
    }
  }

  if (ff_count == 0) {
    if (contains_byte(key, 0x00)) {
      return fail(ErrorKind::kInvalid, "key contains embedded NUL byte");
    }
    if (!is_valid_utf8(key)) {
      return fail(ErrorKind::kInvalid, "object name is not valid UTF-8");
    }
    return ParsedStorageKey{
        .object_name = std::string(key),
        .version_id = {},
        .is_versioned = false,
    };
  }

  if (ff_count > 1) {
    return fail(ErrorKind::kInvalid, "multiple 0xFF delimiters in storage key");
  }

  const std::string_view prefix = key.substr(0, ff_pos);
  const std::string_view suffix = key.substr(ff_pos + 1);
  if (prefix.empty()) {
    return fail(ErrorKind::kInvalid, "empty object name before 0xFF delimiter");
  }
  if (suffix.empty()) {
    return fail(ErrorKind::kInvalid, "empty version ID after 0xFF delimiter");
  }
  if (suffix == "null") {
    return fail(ErrorKind::kInvalid, "version ID cannot be 'null' when delimited with 0xFF");
  }
  if (contains_byte(prefix, 0x00) || contains_byte(suffix, 0x00)) {
    return fail(ErrorKind::kInvalid, "key contains embedded NUL byte");
  }
  if (!is_valid_utf8(prefix)) {
    return fail(ErrorKind::kInvalid, "object name is not valid UTF-8");
  }

  return ParsedStorageKey{
      .object_name = std::string(prefix),
      .version_id = std::string(suffix),
      .is_versioned = true,
  };
}

}  // namespace

bool is_valid_utf8(std::string_view s) noexcept {
  const std::size_t len = s.size();
  std::size_t i = 0;

  while (i < len) {
    const auto b1 = static_cast<std::uint8_t>(s[i++]);
    if (b1 <= 0x7F) {
      continue;
    }
    if (b1 >= 0xC2 && b1 <= 0xDF) {
      if (i >= len) {
        return false;
      }
      const auto b2 = static_cast<std::uint8_t>(s[i++]);
      if ((b2 & 0xC0) != 0x80) {
        return false;
      }
    } else if (b1 == 0xE0) {
      if (i + 1 >= len) {
        return false;
      }
      const auto b2 = static_cast<std::uint8_t>(s[i++]);
      const auto b3 = static_cast<std::uint8_t>(s[i++]);
      if (b2 < 0xA0 || b2 > 0xBF || (b3 & 0xC0) != 0x80) {
        return false;
      }
    } else if (b1 >= 0xE1 && b1 <= 0xEC) {
      if (i + 1 >= len) {
        return false;
      }
      const auto b2 = static_cast<std::uint8_t>(s[i++]);
      const auto b3 = static_cast<std::uint8_t>(s[i++]);
      if ((b2 & 0xC0) != 0x80 || (b3 & 0xC0) != 0x80) {
        return false;
      }
    } else if (b1 == 0xED) {
      if (i + 1 >= len) {
        return false;
      }
      const auto b2 = static_cast<std::uint8_t>(s[i++]);
      const auto b3 = static_cast<std::uint8_t>(s[i++]);
      if (b2 < 0x80 || b2 > 0x9F || (b3 & 0xC0) != 0x80) {
        return false;
      }
    } else if (b1 >= 0xEE && b1 <= 0xEF) {
      if (i + 1 >= len) {
        return false;
      }
      const auto b2 = static_cast<std::uint8_t>(s[i++]);
      const auto b3 = static_cast<std::uint8_t>(s[i++]);
      if ((b2 & 0xC0) != 0x80 || (b3 & 0xC0) != 0x80) {
        return false;
      }
    } else if (b1 == 0xF0) {
      if (i + 2 >= len) {
        return false;
      }
      const auto b2 = static_cast<std::uint8_t>(s[i++]);
      const auto b3 = static_cast<std::uint8_t>(s[i++]);
      const auto b4 = static_cast<std::uint8_t>(s[i++]);
      if (b2 < 0x90 || b2 > 0xBF || (b3 & 0xC0) != 0x80 || (b4 & 0xC0) != 0x80) {
        return false;
      }
    } else if (b1 >= 0xF1 && b1 <= 0xF3) {
      if (i + 2 >= len) {
        return false;
      }
      const auto b2 = static_cast<std::uint8_t>(s[i++]);
      const auto b3 = static_cast<std::uint8_t>(s[i++]);
      const auto b4 = static_cast<std::uint8_t>(s[i++]);
      if ((b2 & 0xC0) != 0x80 || (b3 & 0xC0) != 0x80 || (b4 & 0xC0) != 0x80) {
        return false;
      }
    } else if (b1 == 0xF4) {
      if (i + 2 >= len) {
        return false;
      }
      const auto b2 = static_cast<std::uint8_t>(s[i++]);
      const auto b3 = static_cast<std::uint8_t>(s[i++]);
      const auto b4 = static_cast<std::uint8_t>(s[i++]);
      if (b2 < 0x80 || b2 > 0x8F || (b3 & 0xC0) != 0x80 || (b4 & 0xC0) != 0x80) {
        return false;
      }
    } else {
      return false;
    }
  }
  return true;
}

Result<std::string> build_storage_key(std::string_view object_name, char kind,
                                      std::string_view instance) {
  if (auto valid = validate_object_name(object_name); !valid) {
    return std::unexpected(valid.error());
  }

  if (kind == 'u') {
    if (!instance.empty()) {
      return fail(ErrorKind::kInvalid, "unversioned key must have empty instance");
    }
    return std::string(object_name);
  }
  if (kind == 'v') {
    if (instance.empty() || instance == "null") {
      return fail(ErrorKind::kInvalid, "versioned key requires non-empty non-'null' instance");
    }
    if (contains_byte(instance, 0x00)) {
      return fail(ErrorKind::kInvalid, "version ID contains embedded NUL byte");
    }
    if (contains_byte(instance, kStorageKeyDelimiter)) {
      return fail(ErrorKind::kInvalid, "version ID contains raw 0xFF delimiter");
    }
    std::string out;
    out.reserve(object_name.size() + 1 + instance.size());
    out.append(object_name);
    out.push_back(static_cast<char>(kStorageKeyDelimiter));
    out.append(instance);
    return out;
  }

  return fail(ErrorKind::kInvalid, "storage key kind must be 'u' or 'v'");
}

Result<ParsedStorageKey> parse_storage_key(std::string_view key) {
  return parse_key_unbounded(key);
}

Result<std::string> build_transition_storage_key(std::string_view object_name,
                                                 std::string_view version_id) {
  if (auto valid = validate_object_name(object_name); !valid) {
    return std::unexpected(valid.error());
  }

  if (version_id.empty() || version_id == "null") {
    return std::string(object_name);
  }
  if (contains_byte(version_id, 0x00)) {
    return fail(ErrorKind::kInvalid, "version ID contains embedded NUL byte");
  }
  if (contains_byte(version_id, kStorageKeyDelimiter)) {
    return fail(ErrorKind::kInvalid, "version ID contains raw 0xFF delimiter");
  }

  std::string out;
  out.reserve(object_name.size() + 1 + version_id.size());
  out.append(object_name);
  out.push_back(static_cast<char>(kStorageKeyDelimiter));
  out.append(version_id);
  return out;
}

Result<void> validate_transition_storage_key(std::string_view key) {
  auto parsed = parse_transition_storage_key(key);
  if (!parsed) {
    return std::unexpected(parsed.error());
  }
  return {};
}

Result<ParsedStorageKey> parse_transition_storage_key(std::string_view key) {
  auto parsed = parse_key_unbounded(key);
  if (!parsed) {
    return std::unexpected(parsed.error());
  }
  if (key.size() > kMaxTransitionStorageKeyLength) {
    return fail(ErrorKind::kInvalid, "storage key exceeds 4096 bytes");
  }
  return parsed;
}

}  // namespace tiering
