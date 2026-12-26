// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/policy.h"

#include <bit>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <format>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>

#include "tiering/error.h"
#include "tiering/go_json.h"
#include "tiering/go_math.h"
#include "tiering/storage_key.h"
#include "tiering/transition.h"

namespace tiering {
namespace {

bool is_valid_ascii_printable(std::string_view s) noexcept {
  if (s.empty() || s.size() > 128) {
    return false;
  }
  for (const char ch : s) {
    const auto b = static_cast<std::uint8_t>(ch);
    if (b < 0x21 || b > 0x7E) {
      return false;
    }
  }
  return true;
}

}  // namespace

Result<void> validate_policy(const Policy& policy) {
  if (policy.ewma_alpha <= 0.0 || policy.ewma_alpha >= 1.0 || std::isnan(policy.ewma_alpha) ||
      std::isinf(policy.ewma_alpha)) {
    return fail(ErrorKind::kInvalid,
                std::format("ewma_alpha ({}) must be in (0, 1)", policy.ewma_alpha), EINVAL);
  }

  const std::size_t n_tiers = policy.tiers.size();
  if (n_tiers < 1 || n_tiers > 8) {
    return fail(ErrorKind::kInvalid, std::format("tier count ({}) must be in [1, 8]", n_tiers),
                EINVAL);
  }

  std::unordered_set<std::string_view> seen_classes;
  for (std::size_t i = 0; i < n_tiers; ++i) {
    const Tier& tier = policy.tiers[i];
    if (std::isnan(tier.min_score) || std::isinf(tier.min_score)) {
      return fail(ErrorKind::kInvalid, std::format("tier {} min_score is not finite", i), EINVAL);
    }

    if (i == n_tiers - 1) {
      if (tier.min_score != 0.0) {
        return fail(ErrorKind::kInvalid,
                    std::format("last tier min_score ({}) must be 0", tier.min_score), EINVAL);
      }
    } else {
      if (tier.min_score <= 0.0) {
        return fail(ErrorKind::kInvalid,
                    std::format("tier {} min_score ({}) must be > 0", i, tier.min_score), EINVAL);
      }
      if (tier.min_score <= policy.tiers[i + 1].min_score) {
        return fail(ErrorKind::kInvalid,
                    std::format("tier {} min_score ({}) must be strictly greater than tier {} ({})",
                                i, tier.min_score, i + 1, policy.tiers[i + 1].min_score),
                    EINVAL);
      }
    }

    if (!is_valid_ascii_printable(tier.storage_class)) {
      return fail(ErrorKind::kInvalid,
                  std::format("invalid storage_class {}",
                              go_json_dump(tier.storage_class, false, false).value()),
                  EINVAL);
    }
    if (!seen_classes.insert(tier.storage_class).second) {
      return fail(ErrorKind::kInvalid,
                  std::format("duplicate storage_class {}",
                              go_json_dump(tier.storage_class, false, false).value()),
                  EINVAL);
    }

    for (const std::string& match : tier.also_matches) {
      if (!is_valid_ascii_printable(match)) {
        return fail(
            ErrorKind::kInvalid,
            std::format("invalid also_matches {}", go_json_dump(match, false, false).value()),
            EINVAL);
      }
      if (!seen_classes.insert(match).second) {
        return fail(ErrorKind::kInvalid,
                    std::format("duplicate class in also_matches {}",
                                go_json_dump(match, false, false).value()),
                    EINVAL);
      }
    }
  }

  if (policy.min_object_size_bytes < 0) {
    return fail(ErrorKind::kInvalid, "min_object_size_bytes must be >= 0", EINVAL);
  }
  if (policy.defer_days < 1 || policy.defer_days > 3650) {
    return fail(ErrorKind::kInvalid,
                std::format("defer_days ({}) must be in [1, 3650]", policy.defer_days), EINVAL);
  }
  if (policy.max_eval_horizon_days < 1 || policy.max_eval_horizon_days > 36500) {
    return fail(ErrorKind::kInvalid,
                std::format("max_eval_horizon_days ({}) must be in [1, 36500]",
                            policy.max_eval_horizon_days),
                EINVAL);
  }

  return {};
}

int tier_of(const Policy& policy, std::string_view storage_class) {
  if (storage_class.empty()) {
    storage_class = "STANDARD";
  }
  for (std::size_t i = 0; i < policy.tiers.size(); ++i) {
    const Tier& tier = policy.tiers[i];
    if (tier.storage_class == storage_class) {
      return static_cast<int>(i);
    }
    for (const std::string& match : tier.also_matches) {
      if (match == storage_class) {
        return static_cast<int>(i);
      }
    }
  }
  return -1;
}

int desired_tier(const Policy& policy, double score) {
  if (policy.tiers.empty()) {
    return -1;
  }
  for (std::size_t i = 0; i < policy.tiers.size(); ++i) {
    if (score >= policy.tiers[i].min_score) {
      return static_cast<int>(i);
    }
  }
  return static_cast<int>(policy.tiers.size() - 1);
}

Result<std::int64_t> add_days(std::int64_t today, std::int64_t n) {
  if (n < 0 || today > std::numeric_limits<std::int64_t>::max() - n) {
    return fail(ErrorKind::kInvalid, "day index overflow", EOVERFLOW);
  }
  return today + n;
}

Result<std::optional<std::int64_t>> next_eval_day(const Policy& policy, double score, int tier_idx,
                                                  std::int64_t today) {
  if (tier_idx < 0 || static_cast<std::size_t>(tier_idx) >= policy.tiers.size()) {
    return fail(ErrorKind::kInvalid, "tier index out of range", EINVAL);
  }
  if (std::isnan(score) || std::isinf(score) || score < 0.0) {
    return fail(ErrorKind::kInvalid, "score is invalid (negative or non-finite)", EDOM);
  }
  const double theta = policy.tiers[static_cast<std::size_t>(tier_idx)].min_score;
  if (theta == 0.0) {
    return std::optional<std::int64_t>{std::nullopt};
  }
  if (score < theta) {
    const auto day = add_days(today, 1);
    if (!day) {
      return std::unexpected(day.error());
    }
    return std::optional<std::int64_t>{*day};
  }

  const std::int64_t horizon = policy.max_eval_horizon_days;
  const double q = 1.0 - policy.ewma_alpha;
  const auto pred = [&](std::int64_t k) {
    return score * go_pow(q, static_cast<double>(k)) < theta;
  };

  if (!pred(horizon)) {
    const auto day = add_days(today, horizon);
    if (!day) {
      return std::unexpected(day.error());
    }
    return std::optional<std::int64_t>{*day};
  }

  std::int64_t lo = 1;
  std::int64_t hi = horizon;
  while (lo < hi) {
    const std::int64_t mid = lo + (hi - lo) / 2;
    if (pred(mid)) {
      hi = mid;
    } else {
      lo = mid + 1;
    }
  }
  const auto day = add_days(today, lo);
  if (!day) {
    return std::unexpected(day.error());
  }
  return std::optional<std::int64_t>{*day};
}

Result<Decision> decide(const Policy& policy, double score, const ObjectSnapshot& snapshot,
                        std::string_view key, std::int64_t today) {
  const int cur = tier_of(policy, snapshot.storage_class);
  const int want = desired_tier(policy, score);

  if (cur == -1) {
    const auto next = add_days(today, policy.defer_days);
    if (!next) {
      return std::unexpected(next.error());
    }
    return Decision{
        .action = ActionType::kRecalc,
        .target = {},
        .next_eval_day = *next,
        .blocked_reason = "unknown_storage_class",
        .cur_tier = cur,
        .want_tier = want,
    };
  }

  if (cur == want) {
    const auto next = next_eval_day(policy, score, cur, today);
    if (!next) {
      return std::unexpected(next.error());
    }
    return Decision{
        .action = ActionType::kRecalc,
        .target = {},
        .next_eval_day = *next,
        .blocked_reason = {},
        .cur_tier = cur,
        .want_tier = want,
    };
  }

  const bool is_versioned_key =
      key.find(static_cast<char>(kStorageKeyDelimiter)) != std::string_view::npos;

  // Match Go's int64(resp.Size) two's-complement conversion so sizes >= 2^63 wrap negative and
  // are treated as too_small.
  std::string blocked_reason;
  if (std::bit_cast<std::int64_t>(snapshot.size) < policy.min_object_size_bytes) {
    blocked_reason = "too_small";
  } else if (!snapshot.has_id_tag) {
    blocked_reason = "no_id_tag";
  } else if (!snapshot.is_current && !is_versioned_key) {
    blocked_reason = "null_noncurrent";
  }

  if (!blocked_reason.empty()) {
    const auto next = add_days(today, policy.defer_days);
    if (!next) {
      return std::unexpected(next.error());
    }
    return Decision{
        .action = ActionType::kRecalc,
        .target = {},
        .next_eval_day = *next,
        .blocked_reason = std::move(blocked_reason),
        .cur_tier = cur,
        .want_tier = want,
    };
  }

  return Decision{
      .action = ActionType::kTransition,
      .target = policy.tiers[static_cast<std::size_t>(want)].storage_class,
      .next_eval_day = std::nullopt,
      .blocked_reason = {},
      .cur_tier = cur,
      .want_tier = want,
  };
}

}  // namespace tiering
