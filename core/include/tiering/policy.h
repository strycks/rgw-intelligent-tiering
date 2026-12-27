// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "tiering/error.h"
#include "tiering/transition.h"

namespace tiering {

// A storage class tier boundary ordered hot-to-cold in Policy::tiers.
struct Tier {
  std::string storage_class;
  std::vector<std::string> also_matches;
  double min_score = 0.0;

  bool operator==(const Tier&) const = default;
};

// Rules for EWMA tier classification and evaluation scheduling.
struct Policy {
  double ewma_alpha = 0.0;
  std::vector<Tier> tiers;
  std::int64_t min_object_size_bytes = 0;
  std::int64_t defer_days = 0;
  std::int64_t max_eval_horizon_days = 0;

  bool operator==(const Policy&) const = default;
};

enum class ActionType {
  kRecalc,
  kTransition,
};

// Outcome of policy evaluation for an object.
struct Decision {
  ActionType action = ActionType::kRecalc;
  std::string target;
  // Empty when no further schedule is needed (last tier) or when action is kTransition.
  std::optional<std::int64_t> next_eval_day;
  std::string blocked_reason;
  int cur_tier = -1;
  int want_tier = 0;

  bool operator==(const Decision&) const = default;
};

// Policy failures below return ErrorKind::kInvalid with code EINVAL (invalid policy or tier
// index), EDOM (invalid score), or EOVERFLOW (day overflow).

// Validates all policy invariants.
Result<void> validate_policy(const Policy& policy);

// Returns the index of the tier matching storage_class, or -1 if unknown.
// An empty storage_class canonicalizes to "STANDARD".
int tier_of(const Policy& policy, std::string_view storage_class);

// Returns the index of the hottest tier for which score >= min_score.
// Assumes a valid non-empty tier list ending with min_score == 0.
int desired_tier(const Policy& policy, double score);

// Adds n >= 0 days to today with int64 overflow checking.
Result<std::int64_t> add_days(std::int64_t today, std::int64_t n);

// Projects the next evaluation day via binary search using std::pow.
// Returns an empty optional when the tier's min_score is 0 (no further schedule needed).
Result<std::optional<std::int64_t>> next_eval_day(const Policy& policy, double score, int tier_idx,
                                                  std::int64_t today);

// Evaluates whether to schedule a future recalculation or request a transition.
// Blocked reasons are checked in order: unknown_storage_class (before transition check), then
// too_small, no_id_tag, null_noncurrent.
Result<Decision> decide(const Policy& policy, double score, const ObjectSnapshot& snapshot,
                        std::string_view key, std::int64_t today);

}  // namespace tiering
