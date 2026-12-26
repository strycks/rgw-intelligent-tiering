// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <expected>
#include <string>
#include <utility>

namespace tiering {

// What a caller can do about a failure.
enum class ErrorKind {
  kTransient,       // Nothing was applied; retrying may succeed.
  kUnknownOutcome,  // The write may have been applied; read back before retrying.
  kConflict,        // A compare-and-swap, exclusive create or version check lost.
  kNotFound,
  kInvalid,    // Malformed data or configuration.
  kPermanent,  // Retrying will not help.
  kCancelled,  // A stop was requested before any write was sent.
};

struct Error {
  ErrorKind kind;
  int code = 0;  // Positive errno, or 0 when none applies.
  std::string message;
  std::string phase{};  // Optional operation phase; empty lets the caller supply a default.
};

template <typename T>
using Result = std::expected<T, Error>;

inline std::unexpected<Error> fail(ErrorKind kind, std::string message, int code = 0,
                                   std::string phase = {}) {
  return std::unexpected(
      Error{.kind = kind, .code = code, .message = std::move(message), .phase = std::move(phase)});
}

}  // namespace tiering
