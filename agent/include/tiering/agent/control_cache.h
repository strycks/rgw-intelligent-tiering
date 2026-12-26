// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once
#include <cstdint>
#include <map>
#include <mutex>

#include "tiering/bucket_control.h"
#include "tiering/error.h"
#include "tiering/identity.h"
#include "tiering/store.h"

namespace tiering::agent {
class ControlCache {
 public:
  Result<BucketControl> get(ControlStore& store, const BucketId& bucket);
  void invalidate(const BucketId& bucket);
  Result<void> mark_deleted(ControlStore& store, const BucketId& bucket, std::int64_t day);

 private:
  std::uint64_t epoch(const BucketId& bucket) const;
  std::mutex mutex_;
  // One record per bucket seen. Only deleted buckets need persistent invalidation
  // counts, since late readers can still be holding their previous epoch.
  std::map<BucketId, BucketControl> records_;
  std::map<BucketId, std::uint64_t> epochs_;
};
}  // namespace tiering::agent
