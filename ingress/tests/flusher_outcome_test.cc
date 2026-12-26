// SPDX-License-Identifier: LGPL-2.1-or-later
#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include "flusher_test_support.h"
#include "pipeline_test_support.h"
#include "tiering/bucket_control.h"
#include "tiering/error.h"
#include "tiering/fake_pools.h"
#include "tiering/identity.h"
#include "tiering/ingress/config.h"
#include "tiering/ingress/flusher.h"
#include "tiering/ingress/metrics.h"
#include "tiering/ingress/pipeline.h"
#include "tiering/rados_names.h"
#include "tiering/store.h"

namespace tiering::ingress {
namespace {

using namespace std::chrono_literals;
using test::Gate;
using test::kStart;
using test::make_config;
using test::ShortTempDir;
using test::WaitCounter;

TEST(Flusher, ConflictAfterExternalDeleteRetriesFromBaselineZero) {
  TestHarness h(1);
  h.metrics.set_gauge(Metric::kReadyState, 1);
  auto fl = h.make_flusher();
  const BucketId bucket{.tenant = "t1", .instance = "b1"};
  seed_active(h.pools, bucket, "b1", 64);

  const std::string key = make_key("file.txt");
  const ObjectId obj{.bucket = bucket, .storage_key = key};
  const std::string oid =
      counter_oid("t1", "b1", 0, h.cfg.ingress_id, object_shard_id(djb32(key), 64));
  h.pools.set(FakePool::Counter, oid, key, "5");

  h.counter->faults.set_hook(FakeOp::Swap, [&](std::size_t n, const FakeCall&) {
    if (n == 1) {
      // Simulate GC deleting the key before CAS #1 lands.
      EXPECT_TRUE(h.counter->compare_and_delete(oid, key, "5").has_value());
    }
    return FakeAction::Proceed;
  });

  DeltaBatch batch{{obj, DeltaEntry{.bucket_name = "b1", .count = 1}}};
  ASSERT_TRUE(fl.flush_batch(batch, {}).has_value());
  EXPECT_EQ(get_counter(h.pools, oid, key), 1);
  EXPECT_EQ(h.metrics.get(Metric::kSetConflicts), 1U);
  EXPECT_EQ(h.metrics.get(Metric::kCommittedCounterDelta), 1U);
  EXPECT_GE(h.schedule->faults.calls(FakeOp::Insert), 1U);
  EXPECT_EQ(h.metrics.get_gauge(Metric::kReadyState), 1);
}

TEST(Flusher, ConflictRetryExhaustionDropsChunkWithoutParking) {
  TestHarness h(1);
  h.cfg.counter_cas_conflict_max_attempts = 3;
  h.metrics.set_gauge(Metric::kReadyState, 1);
  auto fl = h.make_flusher();
  const BucketId bucket{.tenant = "t1", .instance = "b1"};
  seed_active(h.pools, bucket, "b1", 64);

  const std::string key = make_key("file.txt");
  const ObjectId obj{.bucket = bucket, .storage_key = key};
  const std::string oid =
      counter_oid("t1", "b1", 0, h.cfg.ingress_id, object_shard_id(djb32(key), 64));

  h.counter->faults.set_hook(FakeOp::Swap, [&](std::size_t n, const FakeCall&) {
    h.pools.set(FakePool::Counter, oid, key, std::to_string(1000 * n));
    return FakeAction::Proceed;
  });

  DeltaBatch batch{{obj, DeltaEntry{.bucket_name = "b1", .count = 5}}};
  ASSERT_TRUE(fl.flush_batch(batch, {}).has_value());
  EXPECT_EQ(h.counter->faults.calls(FakeOp::Swap), 3U);
  EXPECT_EQ(h.metrics.get(Metric::kSetConflictRetryExhausted), 1U);
  EXPECT_EQ(h.metrics.get(Metric::kDroppedDeltaConflict), 5U);
  EXPECT_EQ(h.schedule->faults.calls(FakeOp::Insert), 0U);
  EXPECT_EQ(h.metrics.get_gauge(Metric::kReadyState), 1);
  EXPECT_TRUE(batch.empty());
}

TEST(Flusher, UnknownOutcomeAppliedIsDetectedWithoutSecondWrite) {
  TestHarness h(1);
  h.metrics.set_gauge(Metric::kReadyState, 1);
  auto fl = h.make_flusher();
  const BucketId bucket{.tenant = "t1", .instance = "b1"};
  seed_active(h.pools, bucket, "b1", 64);

  const std::string key = make_key("file.txt");
  const ObjectId obj{.bucket = bucket, .storage_key = key};
  const std::string oid =
      counter_oid("t1", "b1", 0, h.cfg.ingress_id, object_shard_id(djb32(key), 64));
  h.pools.set(FakePool::Counter, oid, key, "10");

  h.counter->faults.set_hook(FakeOp::Swap,
                             [](std::size_t, const FakeCall&) { return FakeAction::LoseReply; });

  DeltaBatch batch{{obj, DeltaEntry{.bucket_name = "b1", .count = 2}}};
  ASSERT_TRUE(fl.flush_batch(batch, {}).has_value());
  EXPECT_EQ(get_counter(h.pools, oid, key), 12);
  EXPECT_EQ(h.metrics.get(Metric::kSetUnknown), 1U);
  EXPECT_EQ(h.metrics.get(Metric::kSetUnknownApplied), 1U);
  EXPECT_EQ(h.counter->faults.calls(FakeOp::Swap), 1U);
  EXPECT_GE(h.schedule->faults.calls(FakeOp::Insert), 1U);
  EXPECT_EQ(h.metrics.get_gauge(Metric::kReadyState), 1);
}

TEST(Flusher, UnknownOutcomeNotAppliedRetriesSameExpectedAndTotal) {
  TestHarness h(1);
  auto fl = h.make_flusher();
  const BucketId bucket{.tenant = "t1", .instance = "b1"};
  seed_active(h.pools, bucket, "b1", 64);

  const std::string key = make_key("file.txt");
  const ObjectId obj{.bucket = bucket, .storage_key = key};
  const std::string oid =
      counter_oid("t1", "b1", 0, h.cfg.ingress_id, object_shard_id(djb32(key), 64));
  h.pools.set(FakePool::Counter, oid, key, "10");

  std::vector<std::string> expected_history;
  h.counter->faults.set_hook(FakeOp::Swap,
                             [&](std::size_t n, const FakeCall& call) -> Result<FakeAction> {
                               expected_history.push_back(std::string(call.updates[0].expected));
                               if (n == 1) {
                                 return fail(ErrorKind::kUnknownOutcome, "timeout before apply");
                               }
                               return FakeAction::Proceed;
                             });

  DeltaBatch batch{{obj, DeltaEntry{.bucket_name = "b1", .count = 2}}};
  ASSERT_TRUE(fl.flush_batch(batch, {}).has_value());
  EXPECT_EQ(get_counter(h.pools, oid, key), 12);
  EXPECT_EQ(h.counter->faults.calls(FakeOp::Swap), 2U);
  EXPECT_EQ(h.metrics.get(Metric::kSetUnknownNotApplied), 1U);
  ASSERT_EQ(expected_history.size(), 2U);
  EXPECT_EQ(expected_history[0], "10");
  EXPECT_EQ(expected_history[1], "10");
}

TEST(Flusher, GhostCommitRecognizesLateWriteWithoutDoubleCount) {
  TestHarness h(1);
  auto fl = h.make_flusher();
  const BucketId bucket{.tenant = "t1", .instance = "b1"};
  seed_active(h.pools, bucket, "b1", 64);

  const std::string key = make_key("file.txt");
  const ObjectId obj{.bucket = bucket, .storage_key = key};
  const std::string oid =
      counter_oid("t1", "b1", 0, h.cfg.ingress_id, object_shard_id(djb32(key), 64));
  h.pools.set(FakePool::Counter, oid, key, "10");

  h.counter->faults.set_hook(FakeOp::Swap,
                             [&](std::size_t n, const FakeCall&) -> Result<FakeAction> {
                               if (n == 1) {
                                 return fail(ErrorKind::kUnknownOutcome, "delayed op");
                               }
                               // Late arrival of attempt 1 sets the prepared value before CAS #2.
                               h.pools.set(FakePool::Counter, oid, key, "12");
                               return FakeAction::Proceed;
                             });

  DeltaBatch batch{{obj, DeltaEntry{.bucket_name = "b1", .count = 2}}};
  ASSERT_TRUE(fl.flush_batch(batch, {}).has_value());
  EXPECT_EQ(get_counter(h.pools, oid, key), 12);
  EXPECT_EQ(h.metrics.get(Metric::kGhostCommits), 1U);
  EXPECT_EQ(h.counter->faults.calls(FakeOp::Swap), 2U);
  EXPECT_EQ(h.metrics.get(Metric::kCommittedCounterDelta), 2U);
}

TEST(Flusher, UnknownOutcomeDeletedBeforeReadbackTreatsAsConflict) {
  TestHarness h(1);
  auto fl = h.make_flusher();
  const BucketId bucket{.tenant = "t1", .instance = "b1"};
  seed_active(h.pools, bucket, "b1", 64);

  const std::string key = make_key("file.txt");
  const ObjectId obj{.bucket = bucket, .storage_key = key};
  const std::string oid =
      counter_oid("t1", "b1", 0, h.cfg.ingress_id, object_shard_id(djb32(key), 64));
  h.pools.set(FakePool::Counter, oid, key, "10");

  h.counter->faults.set_hook(FakeOp::Swap, [](std::size_t n, const FakeCall&) {
    return n == 1 ? FakeAction::LoseReply : FakeAction::Proceed;
  });
  h.counter->faults.set_hook(FakeOp::Read, [&](std::size_t n, const FakeCall&) {
    if (n == 2) {
      EXPECT_TRUE(h.counter->compare_and_delete(oid, key, "12").has_value());
    }
    return FakeAction::Proceed;
  });

  DeltaBatch batch{{obj, DeltaEntry{.bucket_name = "b1", .count = 2}}};
  ASSERT_TRUE(fl.flush_batch(batch, {}).has_value());
  EXPECT_EQ(h.metrics.get(Metric::kSetUnknownConflict), 1U);
  EXPECT_EQ(get_counter(h.pools, oid, key), 2);
}

TEST(Flusher, UnknownOutcomeWithExhaustedReadbackParksWithUnresolvedDelta) {
  TestHarness h(1);
  h.cfg.counter_read_max_attempts = 2;
  h.metrics.set_gauge(Metric::kReadyState, 1);
  auto fl = h.make_flusher();
  const BucketId bucket{.tenant = "t1", .instance = "b1"};
  seed_active(h.pools, bucket, "b1", 64);

  h.counter->faults.set_hook(FakeOp::Swap, [](std::size_t, const FakeCall&) {
    return fail(ErrorKind::kUnknownOutcome, "timeout");
  });
  h.counter->faults.set_hook(FakeOp::Read,
                             [](std::size_t n, const FakeCall&) -> Result<FakeAction> {
                               if (n > 1) {
                                 return fail(ErrorKind::kTransient, "readback transient");
                               }
                               return FakeAction::Proceed;
                             });

  DeltaBatch batch{
      {ObjectId{.bucket = bucket, .storage_key = make_key("file.txt")},
       DeltaEntry{.bucket_name = "b1", .count = 3}},
  };
  const auto res = fl.flush_batch(batch, {});
  ASSERT_FALSE(res.has_value());
  EXPECT_EQ(h.metrics.get_gauge(Metric::kReadyState), 0);
  EXPECT_EQ(h.metrics.get(Metric::kUnresolvedDelta), 3U);
  EXPECT_EQ(h.metrics.get_gauge(Metric::kPendingPreparedChunks), 1);
}

TEST(Flusher, InvalidRawCounterResetsWithOriginalBytesAsExpected) {
  TestHarness h(1);
  auto fl = h.make_flusher();
  const BucketId bucket{.tenant = "t1", .instance = "b1"};
  seed_active(h.pools, bucket, "b1", 64);

  const std::string key = make_key("file.txt");
  const ObjectId obj{.bucket = bucket, .storage_key = key};
  const std::string oid =
      counter_oid("t1", "b1", 0, h.cfg.ingress_id, object_shard_id(djb32(key), 64));
  h.pools.set(FakePool::Counter, oid, key, "007");

  std::string observed_expected;
  h.counter->faults.set_hook(FakeOp::Swap, [&](std::size_t, const FakeCall& call) {
    observed_expected = call.updates[0].expected;
    return FakeAction::Proceed;
  });

  DeltaBatch batch{{obj, DeltaEntry{.bucket_name = "b1", .count = 3}}};
  ASSERT_TRUE(fl.flush_batch(batch, {}).has_value());
  EXPECT_EQ(observed_expected, "007");
  EXPECT_EQ(get_counter(h.pools, oid, key), 3);
  EXPECT_EQ(h.metrics.get(Metric::kInvalidCounterResets), 1U);
}

TEST(Flusher, DropsDeletedBucketAndCommitsActiveSiblingBucket) {
  TestHarness h(1);
  h.metrics.set_gauge(Metric::kReadyState, 1);
  auto fl = h.make_flusher();
  const BucketId b_del{.tenant = "t1", .instance = "b-del"};
  const BucketId b_act{.tenant = "t1", .instance = "b-act"};

  seed_control(h.pools, b_del,
               BucketControl{
                   .bucket_name = "b-del",
                   .shard_version = 0,
                   .num_shards = 64,
                   .reshard_status = std::string(kControlStatusDeleted),
                   .target_num_shards = 64,
                   .deleted_day = 20000,
               });
  seed_active(h.pools, b_act, "b-act", 64);

  const std::string key_a = make_key("objA.txt");
  const std::string key_b = make_key("objB.txt");
  DeltaBatch batch{
      {ObjectId{.bucket = b_del, .storage_key = key_a},
       DeltaEntry{.bucket_name = "b-del", .count = 4}},
      {ObjectId{.bucket = b_act, .storage_key = key_b},
       DeltaEntry{.bucket_name = "b-act", .count = 1}},
  };
  ASSERT_TRUE(fl.flush_batch(batch, {}).has_value());
  EXPECT_EQ(h.metrics.get(Metric::kDroppedDeltasDeletedBucket), 4U);
  const std::string oid_b =
      counter_oid("t1", "b-act", 0, h.cfg.ingress_id, object_shard_id(djb32(key_b), 64));
  EXPECT_EQ(get_counter(h.pools, oid_b, key_b), 1);
  EXPECT_EQ(h.metrics.get_gauge(Metric::kReadyState), 1);
}

TEST(Flusher, DropsOverflowingKeyWhileCommittingValidSiblingInSameChunk) {
  TestHarness h(1);
  h.metrics.set_gauge(Metric::kReadyState, 1);
  auto fl = h.make_flusher();
  const BucketId bucket{.tenant = "t1", .instance = "b1"};
  seed_active(h.pools, bucket, "b1", 1);

  const std::string key_a = make_key("big.bin");
  const std::string key_b = make_key("small.bin");
  const std::string oid = counter_oid("t1", "b1", 0, h.cfg.ingress_id, 0);
  h.pools.set(FakePool::Counter, oid, key_a,
              std::to_string(std::numeric_limits<std::int64_t>::max()));
  h.pools.set(FakePool::Counter, oid, key_b, "5");

  std::vector<std::string> swapped_keys;
  h.counter->faults.set_hook(FakeOp::Swap, [&](std::size_t, const FakeCall& call) {
    for (const auto& u : call.updates) {
      swapped_keys.push_back(u.key);
    }
    return FakeAction::Proceed;
  });

  DeltaBatch batch{
      {ObjectId{.bucket = bucket, .storage_key = key_a},
       DeltaEntry{.bucket_name = "b1", .count = 1}},
      {ObjectId{.bucket = bucket, .storage_key = key_b},
       DeltaEntry{.bucket_name = "b1", .count = 1}},
  };
  ASSERT_TRUE(fl.flush_batch(batch, {}).has_value());
  EXPECT_EQ(get_counter(h.pools, oid, key_a), std::numeric_limits<std::int64_t>::max());
  EXPECT_EQ(get_counter(h.pools, oid, key_b), 6);
  EXPECT_EQ(h.counter->faults.calls(FakeOp::Swap), 1U);
  ASSERT_EQ(swapped_keys.size(), 1U);
  EXPECT_EQ(swapped_keys[0], key_b);
  EXPECT_EQ(h.metrics.get(Metric::kInvalidCounterDeltaDropped), 1U);
  EXPECT_EQ(h.metrics.get(Metric::kCommittedCounterDelta), 1U);
  EXPECT_EQ(h.metrics.get_gauge(Metric::kReadyState), 1);
  EXPECT_EQ(h.metrics.get_gauge(Metric::kPendingPreparedChunks), 0);
  EXPECT_TRUE(batch.empty());
  const auto sched_oids = h.pools.names(FakePool::Schedule);
  ASSERT_EQ(sched_oids.size(), 1U);
  EXPECT_EQ(h.pools.get(FakePool::Schedule, sched_oids[0], key_b), "1");
  EXPECT_FALSE(h.pools.get(FakePool::Schedule, sched_oids[0], key_a).has_value());
}

TEST(Flusher, ConflictReadExhaustionCountsOnlyRemainingKeys) {
  TestHarness h;
  auto fl = h.make_flusher();
  const BucketId bucket{.tenant = "", .instance = "b"};
  seed_active(h.pools, bucket, "b", 1);
  const auto oid = counter_oid("", "b", 0, h.cfg.ingress_id, 0);
  h.pools.set(FakePool::Counter, oid, "full",
              std::to_string(std::numeric_limits<std::int64_t>::max()));
  h.counter->faults.set_hook(FakeOp::Swap, [](std::size_t, const FakeCall&) {
    return fail(ErrorKind::kConflict, "deleted");
  });
  h.counter->faults.set_hook(FakeOp::Read,
                             [](std::size_t n, const FakeCall&) -> Result<FakeAction> {
                               if (n > 1) {
                                 return fail(ErrorKind::kTransient, "unavailable");
                               }
                               return FakeAction::Proceed;
                             });
  DeltaBatch batch{{ObjectId{bucket, "full"}, DeltaEntry{"b", 1}},
                   {ObjectId{bucket, "other"}, DeltaEntry{"b", 5}}};
  ASSERT_TRUE(fl.flush_batch(batch, {}).has_value());
  EXPECT_TRUE(batch.empty());
  EXPECT_EQ(h.metrics.get(Metric::kInvalidCounterDeltaDropped), 1U);
  EXPECT_EQ(h.metrics.get(Metric::kDroppedDeltaRead), 5U);
}

}  // namespace
}  // namespace tiering::ingress
