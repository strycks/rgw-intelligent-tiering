// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include "tiering/error.h"

namespace tiering {

inline constexpr std::string_view kModeOid = "tiering.mode";
inline constexpr std::string_view kModeKeyDaySeconds = "day_seconds";

inline constexpr std::uint64_t kMaxShardCount = std::uint64_t{1} << 32;
inline constexpr std::int64_t kMinDaySeconds = 1;
inline constexpr std::int64_t kMaxDaySeconds = 86400;
inline constexpr std::int64_t kDefaultDaySeconds = 86400;

// Unsigned 32-bit DJB32 hash over raw bytes (treats each byte as 0..255, starting from 5381).
std::uint32_t djb32(std::string_view data) noexcept;

// Builds the worker routing input `T.B.K` (retains leading dot when tenant is empty).
std::string worker_input(std::string_view tenant, std::string_view bucket_instance,
                         std::string_view storage_key);

// Computes worker index in [0, worker_count) from a worker hash, or 0 when worker_count <= 0.
int worker_id(std::uint32_t worker_hash, int worker_count) noexcept;

// Computes persisted shard index in [0, num_shards) from an object hash, or 0 when num_shards ==
// 0.
std::uint64_t object_shard_id(std::uint32_t object_hash, std::uint64_t num_shards) noexcept;

// Builds `T.B` (leading dot when tenant is empty).
std::string control_oid(std::string_view tenant, std::string_view bucket_instance);

// Builds `T.B.V.S`.
std::string state_oid(std::string_view tenant, std::string_view bucket_instance,
                      std::uint64_t shard_version, std::uint64_t shard_number);

// Builds `T.B.V.I.S`.
std::string counter_oid(std::string_view tenant, std::string_view bucket_instance,
                        std::uint64_t shard_version, std::uint32_t ingress_id,
                        std::uint64_t shard_number);

// Builds `D.T.B.V.S` (double dot when tenant is empty). Rejects negative `day`.
Result<std::string> schedule_oid(std::int64_t day, std::string_view tenant,
                                 std::string_view bucket_instance, std::uint64_t shard_version,
                                 std::uint64_t shard_number);

// Computes UTC day index `unix_seconds / day_seconds`.
// Rejects negative `unix_seconds` and `day_seconds` outside [1, 86400].
Result<std::int64_t> day_index(std::int64_t unix_seconds, std::int64_t day_seconds);

// Strictly parses an ASCII decimal string in [0, INT64_MAX]: digits only, no signs or whitespace,
// and no leading zeros except for "0".
Result<std::int64_t> parse_canonical_int64(std::string_view s);

// Strictly parses an ASCII decimal string in [min, max]: digits only, no signs or whitespace, and
// no leading zeros except for "0".
Result<std::uint64_t> parse_canonical_uint64(std::string_view s, std::uint64_t min,
                                             std::uint64_t max);

// Strictly parses a canonical `day_seconds` value in [1, 86400].
Result<std::int64_t> parse_day_seconds(std::string_view s);

// Validates `base` against `^[a-z0-9][a-z0-9-]{0,62}$`.
Result<void> validate_base_namespace(std::string_view base);

// Returns `<base>-d<day_seconds>`.
std::string effective_namespace(std::string_view base, std::int64_t day_seconds);

}  // namespace tiering
