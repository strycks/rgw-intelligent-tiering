// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "tiering/error.h"

namespace tiering {

inline constexpr std::uint8_t kStateFormatVersion = 1;
inline constexpr std::uint8_t kStateFlagDeleted = 0x01;
inline constexpr std::uint8_t kStateFlagPending = 0x02;
inline constexpr std::size_t kStateBaseLength = 44;

struct PendingTransition {
  std::uint64_t lease_until_unix_ms = 0;
  std::string target;
  std::string job_id;

  bool operator==(const PendingTransition&) const = default;
};

struct TieringState {
  std::uint64_t generation = 0;
  double score = 0.0;
  std::int64_t last_eval_day = 0;
  std::int64_t next_eval_day = -1;
  std::int64_t last_cnt = 0;
  bool deleted = false;
  std::optional<PendingTransition> pending;

  bool operator==(const TieringState&) const = default;
};

// Serializes TieringState v1 in big-endian byte order. Normalizes -0.0 score to +0.0 and enforces
// all state invariants.
Result<std::vector<std::byte>> encode_tiering_state(const TieringState& state);

// Deserializes and validates TieringState v1 from big-endian bytes. Normalizes -0.0 score to +0.0.
Result<TieringState> decode_tiering_state(std::span<const std::byte> data);

}  // namespace tiering
