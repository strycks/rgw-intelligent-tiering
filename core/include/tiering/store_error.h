// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <functional>
#include <span>

#include "tiering/error.h"

namespace tiering {

// Classify positive errno values. Exclusive create handles EEXIST at the call site.
ErrorKind read_error_kind(int code) noexcept;
ErrorKind write_error_kind(int code) noexcept;
ErrorKind compare_error_kind(int code) noexcept;

// Convert librados return codes to a positive errno or zero. A failed comparison
// proves the write did not apply even when another status is ambiguous.
int write_errno(int result, std::span<const int> comparisons) noexcept;

// Both the removal and stat return zero or a positive errno.
Result<void> classify_remove_if_version(int code, const std::function<int()>& stat);

}  // namespace tiering
