// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/agent/control_cache.h"

#include <cstdint>
#include <mutex>

#include "tiering/bucket_control.h"
#include "tiering/error.h"
#include "tiering/identity.h"
#include "tiering/store.h"

namespace tiering::agent {
std::uint64_t ControlCache::epoch(const BucketId& bucket) const {
  auto it = epochs_.find(bucket);
  return it == epochs_.end() ? 0 : it->second;
}

Result<BucketControl> ControlCache::get(ControlStore& store, const BucketId& bucket) {
  std::unique_lock lock(mutex_);
  if (auto it = records_.find(bucket); it != records_.end()) {
    return it->second;
  }
  const auto start = epoch(bucket);
  lock.unlock();

  auto record = store.read(bucket);
  if (!record) {
    return record;
  }

  lock.lock();
  // Prefer an entry populated while we waited, and skip caching if invalidate() ran meanwhile.
  if (auto it = records_.find(bucket); it != records_.end()) {
    return it->second;
  }
  if (start == epoch(bucket)) {
    records_.emplace(bucket, *record);
  }
  return record;
}

void ControlCache::invalidate(const BucketId& bucket) {
  const std::scoped_lock lock(mutex_);
  records_.erase(bucket);
  ++epochs_[bucket];
}

Result<void> ControlCache::mark_deleted(ControlStore& store, const BucketId& bucket,
                                        std::int64_t day) {
  auto result = store.mark_deleted(bucket, day);
  // Invalidate even on conflict or unknown outcome because another worker may have marked it.
  invalidate(bucket);
  return result;
}
}  // namespace tiering::agent
