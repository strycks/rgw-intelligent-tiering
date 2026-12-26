// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <nlohmann/json_fwd.hpp>

#include "tiering/error.h"
#include "tiering/policy.h"

namespace tiering {
// Decode the schema only. Commands that use the policy also call validate_policy.
Result<Policy> parse_policy(const nlohmann::json& object);
}  // namespace tiering
