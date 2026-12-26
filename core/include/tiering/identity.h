// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <compare>
#include <string>

namespace tiering {

// The instance changes when a bucket is deleted and created again, so a name alone is ambiguous.
struct BucketId {
  std::string tenant;  // Empty for buckets without a tenant.
  std::string instance;

  auto operator<=>(const BucketId&) const = default;
};

struct ObjectId {
  BucketId bucket;
  // Object name, or name + 0xFF + version ID. 0xFF never occurs in UTF-8, so the split is unique.
  std::string storage_key;

  auto operator<=>(const ObjectId&) const = default;
};

}  // namespace tiering
