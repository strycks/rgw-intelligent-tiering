// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/policy_json.h"

#include <expected>
#include <format>
#include <nlohmann/json.hpp>
#include <vector>

#include "tiering/error.h"
#include "tiering/policy.h"
#include "tiering/strict_json.h"

namespace tiering {
Result<Policy> parse_policy(const nlohmann::json& object) {
  if (!object.is_object()) {
    return fail(ErrorKind::kInvalid, "policy must be an object");
  }
  Policy policy;
  std::vector<nlohmann::json> tiers;
  const auto fields = JsonFields(object, "policy")
                          .optional("ewma_alpha", policy.ewma_alpha)
                          .optional("tiers", tiers)
                          .optional("min_object_size_bytes", policy.min_object_size_bytes)
                          .optional("defer_days", policy.defer_days)
                          .optional("max_eval_horizon_days", policy.max_eval_horizon_days)
                          .finish();
  if (!fields) {
    return std::unexpected(fields.error());
  }
  for (const auto& entry : tiers) {
    auto& tier = policy.tiers.emplace_back();
    const auto parsed = JsonFields(entry, std::format("policy.tiers[{}]", policy.tiers.size() - 1))
                            .optional("storage_class", tier.storage_class)
                            .optional("also_matches", tier.also_matches)
                            .optional("min_score", tier.min_score)
                            .finish();
    if (!parsed) {
      return std::unexpected(parsed.error());
    }
  }
  return policy;
}
}  // namespace tiering
