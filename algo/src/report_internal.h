// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <filesystem>
#include <string>

#include "tiering/error.h"
#include "tiering/policy.h"

namespace tiering::algo::report_detail {

// Reports whether path exists (following symlinks); only ENOENT counts as absent.
Result<bool> stat_optional(const std::filesystem::path& path);

// Serializes a Policy using Go-compatible indented JSON with a trailing newline.
Result<std::string> encode_policy_json(const Policy& policy);

}  // namespace tiering::algo::report_detail
