// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>

#include "tiering/error.h"

namespace tiering {

inline constexpr std::uint64_t kBootstrapShardVersion = 0;
inline constexpr std::uint64_t kBootstrapNumShards = 65536;
inline constexpr std::uint64_t kBootstrapTargetNumShards = 65536;

inline constexpr std::string_view kControlStatusActive = "ACTIVE";
inline constexpr std::string_view kControlStatusResharding = "RESHARDING";
inline constexpr std::string_view kControlStatusDeleted = "DELETED";
inline constexpr std::string_view kControlStatusPurged = "PURGED";

inline constexpr std::string_view kControlKeyBucketName = "bucket_name";
inline constexpr std::string_view kControlKeyShardVersion = "shard_version";
inline constexpr std::string_view kControlKeyNumShards = "num_shards";
inline constexpr std::string_view kControlKeyReshardStatus = "reshard_status";
inline constexpr std::string_view kControlKeyTargetNumShards = "target_num_shards";
inline constexpr std::string_view kControlKeyDeletedDay = "deleted_day";

// Exact OMAP key list every reader requests from a bucket control object.
inline constexpr std::array<std::string_view, 6> kControlFields = {
    kControlKeyBucketName,    kControlKeyShardVersion,    kControlKeyNumShards,
    kControlKeyReshardStatus, kControlKeyTargetNumShards, kControlKeyDeletedDay,
};

// Per-bucket record that tells every component how the bucket's objects are sharded and whether the
// bucket still exists.
struct BucketControl {
  std::string bucket_name;
  std::uint64_t shard_version = 0;
  std::uint64_t num_shards = 0;
  std::string reshard_status;  // ACTIVE, RESHARDING, DELETED or PURGED.
  std::uint64_t target_num_shards = 0;
  std::optional<std::int64_t> deleted_day;  // Set only for DELETED and PURGED.

  bool operator==(const BucketControl&) const = default;
};

// Parses a BucketControl from OMAP text fields. Requires bucket_name, shard_version, num_shards,
// reshard_status and target_num_shards. `deleted_day` is required (canonical non-negative int64)
// for DELETED and PURGED, and forbidden for any other status.
Result<BucketControl> parse_bucket_control(const std::map<std::string, std::string>& fields);

// Validates invariants and formats a BucketControl into OMAP text fields.
Result<std::map<std::string, std::string>> format_bucket_control(const BucketControl& control);

}  // namespace tiering
