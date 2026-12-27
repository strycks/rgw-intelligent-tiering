// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/agent/control_cache.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <functional>
#include <optional>
#include <stop_token>
#include <string_view>

#include "tiering/bucket_control.h"
#include "tiering/error.h"
#include "tiering/fake_pools.h"
#include "tiering/identity.h"
#include "tiering/store.h"

namespace tiering::agent {
namespace {
struct ControlCacheTest : testing::Test {
  FakePools pools;
  ControlCache cache;
  BucketId bucket{"", "b1"};
  BucketControl active{"b1", 0, 1, "ACTIVE", 1, std::nullopt};
};

TEST_F(ControlCacheTest, CachesOnlySuccessfulReads) {
  auto store = pools.control();
  for (int i = 0; i < 2; ++i) {
    auto missing = cache.get(*store, bucket);
    ASSERT_FALSE(missing);
    EXPECT_EQ(missing.error().kind, ErrorKind::kNotFound);
  }
  store->faults.set_hook(FakeOp::Read, [](auto, const auto&) -> Result<FakeAction> {
    return fail(ErrorKind::kTransient, "retry");
  });
  for (int i = 0; i < 2; ++i) {
    EXPECT_FALSE(cache.get(*store, bucket));
  }
  EXPECT_EQ(store->faults.calls(FakeOp::Read), 4U);
  auto reader = pools.control();
  ASSERT_TRUE(reader->create(bucket, active));
  EXPECT_EQ(cache.get(*reader, bucket), active);
  EXPECT_EQ(cache.get(*reader, bucket), active);
  EXPECT_EQ(reader->faults.calls(FakeOp::Read), 1U);
}

TEST_F(ControlCacheTest, InvalidatesAfterSuccessAndFailure) {
  auto store = pools.control();
  ASSERT_TRUE(store->create(bucket, active));
  EXPECT_EQ(cache.get(*store, bucket), active);
  ASSERT_TRUE(cache.mark_deleted(*store, bucket, 20000));
  auto deleted = cache.get(*store, bucket);
  ASSERT_TRUE(deleted);
  EXPECT_EQ(deleted->reshard_status, "DELETED");
  EXPECT_EQ(deleted->deleted_day, 20000);
  store->faults.set_hook(FakeOp::MarkDeleted, [](auto, const auto&) -> Result<FakeAction> {
    return fail(ErrorKind::kTransient, "retry");
  });
  auto error = cache.mark_deleted(*store, bucket, 20001);
  ASSERT_FALSE(error);
  EXPECT_EQ(error.error().kind, ErrorKind::kTransient);
  EXPECT_EQ(cache.get(*store, bucket), *deleted);
  EXPECT_EQ(store->faults.calls(FakeOp::Read), 3U);
}

// Interleave a second store after the read but before its result reaches the cache.
struct InterleavedRead final : ControlStore {
  ControlStore& store;
  std::function<void()> after;

  explicit InterleavedRead(ControlStore& source) : store(source) {}

  Result<BucketControl> read(const BucketId& id) override {
    auto record = store.read(id);
    after();
    return record;
  }

  Result<void> list_objects(const ObjectVisitor& visit, std::stop_token stop) override {
    return store.list_objects(visit, stop);
  }

  Result<void> create(const BucketId& id, const BucketControl& value) override {
    return store.create(id, value);
  }

  Result<void> rename(const BucketId& id, std::string_view name) override {
    return store.rename(id, name);
  }

  Result<void> mark_deleted(const BucketId& id, std::int64_t day) override {
    return store.mark_deleted(id, day);
  }

  Result<void> mark_purged(const BucketId& id) override { return store.mark_purged(id); }
};

TEST_F(ControlCacheTest, NeverPublishesInvalidatedRead) {
  auto first = pools.control();
  auto second = pools.control();
  ASSERT_TRUE(first->create(bucket, active));
  InterleavedRead reader(*first);
  reader.after = [&] { ASSERT_TRUE(cache.mark_deleted(*second, bucket, 100)); };
  EXPECT_EQ(cache.get(reader, bucket), active);
  auto current = cache.get(*second, bucket);
  ASSERT_TRUE(current);
  EXPECT_EQ(current->deleted_day, 100);
  EXPECT_EQ(cache.get(*second, bucket), *current);
  EXPECT_EQ(second->faults.calls(FakeOp::Read), 1U);
}

TEST_F(ControlCacheTest, ReturnsNewerCachedRecord) {
  auto first = pools.control();
  auto second = pools.control();
  ASSERT_TRUE(first->create(bucket, active));
  InterleavedRead reader(*first);
  reader.after = [&] {
    ASSERT_TRUE(cache.mark_deleted(*second, bucket, 100));
    ASSERT_TRUE(cache.get(*second, bucket));
  };
  auto result = cache.get(reader, bucket);
  ASSERT_TRUE(result);
  EXPECT_EQ(result->deleted_day, 100);
}

TEST_F(ControlCacheTest, UnrelatedInvalidationDoesNotPreventCaching) {
  auto store = pools.control();
  ASSERT_TRUE(store->create(bucket, active));
  InterleavedRead reader(*store);
  reader.after = [&] { cache.invalidate({"other", "b1"}); };
  EXPECT_EQ(cache.get(reader, bucket), active);
  EXPECT_EQ(cache.get(*store, bucket), active);
  EXPECT_EQ(store->faults.calls(FakeOp::Read), 1U);
}
}  // namespace
}  // namespace tiering::agent
