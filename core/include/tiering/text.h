// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <string_view>

namespace tiering {

// Trims leading and trailing Unicode White_Space characters, matching Go's strings.TrimSpace.
std::string_view trim_space(std::string_view text) noexcept;

// Returns true if text is empty after trimming Go Unicode White_Space characters.
inline bool is_blank(std::string_view text) noexcept { return trim_space(text).empty(); }

}  // namespace tiering
