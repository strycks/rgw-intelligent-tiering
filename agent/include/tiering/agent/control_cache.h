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
// Thread-safe cache of BucketControl records shared across workers. Each caller supplies its own
// thread-local ControlStore; the lock is never held across store I/O.
class ControlCache {
 public:
  // Returns the cached record or reads from `store`. The epoch check blocks stale reinsertion after
  // invalidate(); if another reader refills the cache during I/O, get() returns that entry instead.
  Result<BucketControl> get(ControlStore& store, const BucketId& bucket);
  // Evicts `bucket` and bumps its epoch so concurrent in-flight reads do not cache stale data.
  void invalidate(const BucketId& bucket);
  // Marks `bucket` DELETED in `store` and always invalidates the cache afterward, even on error.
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
