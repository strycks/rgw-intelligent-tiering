// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <cstddef>
#include <string>
#include <string_view>

#include "tiering/error.h"

namespace tiering {

// Raw delimiter separating object_name and version_id in storage key K.
// This byte never appears in valid UTF-8 (RFC 3629), so splitting on it is unambiguous.
inline constexpr unsigned char kStorageKeyDelimiter = 0xFF;

// Maximum storage key length accepted by the transition wire protocol.
inline constexpr std::size_t kMaxTransitionStorageKeyLength = 4096;

struct ParsedStorageKey {
  std::string object_name;
  std::string version_id;
  bool is_versioned = false;

  bool operator==(const ParsedStorageKey&) const = default;
};

// Returns true when `s` is valid UTF-8 per RFC 3629 (rejects overlong encodings, surrogates, and
// code points above U+10FFFF).
bool is_valid_utf8(std::string_view s) noexcept;

// Builds storage key K using access-event rules:
// - `object_name` must be non-empty, valid UTF-8, and contain no NUL or 0xFF bytes.
// - For `kind == 'u'`, `instance` must be empty; returns `object_name`.
// - For `kind == 'v'`, `instance` must be non-empty, not "null", and contain no NUL or 0xFF bytes;
//   returns `object_name + 0xFF + instance`.
// - No upper length limit is imposed here.
Result<std::string> build_storage_key(std::string_view object_name, char kind,
                                      std::string_view instance);

// Parses storage key K using access-event rules (no upper length limit).
// Accepts either a valid UTF-8, NUL-free unversioned key or `prefix + 0xFF + suffix` where
// `prefix` is non-empty, valid UTF-8 and NUL-free, and `suffix` is non-empty, not "null", NUL-free,
// and contains no further 0xFF bytes.
Result<ParsedStorageKey> parse_storage_key(std::string_view key);

// Builds storage key K using transition-protocol rules:
// - `object_name` must be non-empty, valid UTF-8, and contain no NUL or 0xFF bytes.
// - Empty or literal "null" `version_id` is normalized to unversioned `object_name`.
// - Any other `version_id` must contain no NUL or 0xFF bytes and is appended after 0xFF.
// - No upper length limit is imposed by this builder; validate_transition_storage_key enforces it.
Result<std::string> build_transition_storage_key(std::string_view object_name,
                                                 std::string_view version_id);

// Validates storage key K using transition-protocol rules (same character and delimiter rules as
// parse_storage_key, plus the 4096-byte upper bound).
Result<void> validate_transition_storage_key(std::string_view key);

// Validates and splits storage key K using transition-protocol rules.
Result<ParsedStorageKey> parse_transition_storage_key(std::string_view key);

}  // namespace tiering
