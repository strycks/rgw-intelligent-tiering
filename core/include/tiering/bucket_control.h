// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <cstdint>
#include <optional>
#include <string>

namespace tiering {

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

}  // namespace tiering
