// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/ingress/flusher.h"

#include <gtest/gtest.h>

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include "flusher_test_support.h"
#include "pipeline_test_support.h"
#include "tiering/bucket_control.h"
#include "tiering/clock.h"
#include "tiering/error.h"
#include "tiering/fake_pools.h"
#include "tiering/identity.h"
#include "tiering/ingress/config.h"
#include "tiering/ingress/metrics.h"
#include "tiering/ingress/pipeline.h"
#include "tiering/rados_names.h"

namespace tiering::ingress {
namespace {

using namespace std::chrono_literals;
using test::Gate;
using test::kStart;
using test::make_config;
using test::ShortTempDir;
using test::WaitCounter;

TEST(Flusher, FrozenSetRetriesReusePreparedTotalWithoutRereading) {
  TestHarness h(1);
  auto fl = h.make_flusher();
  const BucketId bucket{.tenant = "", .instance = "test-inst"};
  seed_active(h.pools, bucket, "test-bucket");

  const std::string key_a = make_key("report.pdf");
  const ObjectId obj_a{.bucket = bucket, .storage_key = key_a};
  const std::uint64_t shard = object_shard_id(djb32(key_a), 65536);
  const std::string oid_a = counter_oid("", "test-inst", 0, h.cfg.ingress_id, shard);
  h.pools.set(FakePool::Counter, oid_a, key_a, "100");

  std::vector<std::int64_t> sent_totals;
  h.counter->faults.set_hook(FakeOp::Swap,
                             [&](std::size_t n, const FakeCall& call) -> Result<FakeAction> {
                               sent_totals.push_back(call.updates[0].total);
                               if (n <= 2) {
                                 return fail(ErrorKind::kTransient, "temporary write failure");
                               }
                               return FakeAction::Proceed;
                             });

  DeltaBatch batch1{{obj_a, DeltaEntry{.bucket_name = "test-bucket", .count = 7}}};
  ASSERT_TRUE(fl.flush_batch(batch1, {}).has_value());
  EXPECT_EQ(h.counter->faults.calls(FakeOp::Read), 1U);
  EXPECT_EQ(h.counter->faults.calls(FakeOp::Swap), 3U);
  ASSERT_EQ(sent_totals.size(), 3U);
  for (const auto total : sent_totals) {
    EXPECT_EQ(total, 107);
  }
  EXPECT_EQ(get_counter(h.pools, oid_a, key_a), 107);
  EXPECT_TRUE(batch1.empty());

  DeltaBatch batch2{{obj_a, DeltaEntry{.bucket_name = "test-bucket", .count = 5}}};
  ASSERT_TRUE(fl.flush_batch(batch2, {}).has_value());
  EXPECT_EQ(h.counter->faults.calls(FakeOp::Read), 2U);
  EXPECT_EQ(h.counter->faults.calls(FakeOp::Swap), 4U);
  ASSERT_EQ(sent_totals.size(), 4U);
  EXPECT_EQ(sent_totals[3], 112);
  EXPECT_EQ(get_counter(h.pools, oid_a, key_a), 112);
}

TEST(Flusher, OverflowingDeltaIsDroppedWithoutWrapping) {
  TestHarness h(2);
  auto fl = h.make_flusher();
  const BucketId bucket{.tenant = "t1", .instance = "b-overflow"};
  seed_active(h.pools, bucket, "overflow-bucket");

  const std::string key_a = make_key("big-file");
  const ObjectId obj_a{.bucket = bucket, .storage_key = key_a};
  const std::string oid_a =
      counter_oid("t1", "b-overflow", 0, h.cfg.ingress_id, object_shard_id(djb32(key_a), 65536));
  const std::int64_t initial = std::numeric_limits<std::int64_t>::max() - 2;
  h.pools.set(FakePool::Counter, oid_a, key_a, std::to_string(initial));

  DeltaBatch batch{{obj_a, DeltaEntry{.bucket_name = "overflow-bucket", .count = 5}}};
  ASSERT_TRUE(fl.flush_batch(batch, {}).has_value());
  EXPECT_EQ(get_counter(h.pools, oid_a, key_a), initial);
  EXPECT_EQ(h.metrics.get(Metric::kInvalidCounterDeltaDropped), 5U);
  EXPECT_TRUE(batch.empty());
}

TEST(Flusher, ScheduleExhaustedRecordsMissingAndKeepsCommittedCounter) {
  TestHarness h(3);
  h.cfg.schedule_max_attempts = 2;
  auto fl = h.make_flusher();
  const BucketId bucket{.tenant = "", .instance = "b-sched"};
  const std::string key_a = make_key("sched-file");
  const ObjectId obj_a{.bucket = bucket, .storage_key = key_a};

  h.schedule->faults.set_hook(FakeOp::Insert, [](std::size_t, const FakeCall&) {
    return fail(ErrorKind::kTransient, "schedule unavailable");
  });

  DeltaBatch batch{{obj_a, DeltaEntry{.bucket_name = "b-sched-name", .count = 3}}};
  ASSERT_TRUE(fl.flush_batch(batch, {}).has_value());
  EXPECT_EQ(h.metrics.get(Metric::kCommittedCounterDelta), 3U);
  EXPECT_EQ(h.metrics.get(Metric::kScheduleAttempts), 2U);
  EXPECT_EQ(h.metrics.get(Metric::kScheduleMissing), 1U);
  EXPECT_EQ(h.metrics.get(Metric::kScheduleRetryExhausted), 1U);
}

TEST(Flusher, InterruptedScheduleBackoffCountsExhaustionAfterCommit) {
  struct BackoffClock final : Clock {
    std::stop_source stop;

    WallTime now() const override { return kStart; }

    SteadyTime steady_now() const override { return {}; }

    bool sleep_for(std::chrono::nanoseconds, std::stop_token) override {
      stop.request_stop();
      return false;
    }

    bool wait_until(std::unique_lock<std::mutex>&, std::condition_variable_any&, SteadyTime,
                    std::stop_token, const std::function<bool()>&) override {
      ADD_FAILURE() << "unexpected wait";
      return false;
    }
  } clock;

  TestHarness h;
  Flusher fl(0, h.cfg, *h.control, *h.counter, *h.schedule, h.cache, h.metrics, clock, 1);
  h.schedule->faults.set_hook(FakeOp::Insert, [](std::size_t, const FakeCall&) {
    return fail(ErrorKind::kTransient, "schedule unavailable");
  });
  DeltaBatch batch{{ObjectId{BucketId{"", "b"}, "key"}, DeltaEntry{"b", 1}}};
  EXPECT_TRUE(fl.flush_batch(batch, clock.stop.get_token()).has_value());
  EXPECT_TRUE(clock.stop.stop_requested());
  EXPECT_TRUE(batch.empty());
  EXPECT_EQ(h.metrics.get(Metric::kCommittedCounterDelta), 1U);
  EXPECT_EQ(h.metrics.get(Metric::kScheduleMissing), 1U);
  EXPECT_EQ(h.metrics.get(Metric::kScheduleRetryExhausted), 1U);
}

TEST(Flusher, SchedulePermanentErrorRecordsMissingWithoutParking) {
  TestHarness h(3);
  h.metrics.set_gauge(Metric::kReadyState, 1);
  auto fl = h.make_flusher();
  const BucketId bucket{.tenant = "", .instance = "b-sched-perm"};
  seed_active(h.pools, bucket, "b-sched-perm");
  const std::string key_a = make_key("sched-perm-file");
  const ObjectId obj_a{.bucket = bucket, .storage_key = key_a};

  h.schedule->faults.set_hook(FakeOp::Insert, [](std::size_t, const FakeCall&) {
    return fail(ErrorKind::kPermanent, "schedule permission denied");
  });

  DeltaBatch batch{{obj_a, DeltaEntry{.bucket_name = "b-sched-perm", .count = 4}}};
  ASSERT_TRUE(fl.flush_batch(batch, {}).has_value());
  EXPECT_EQ(h.metrics.get(Metric::kCommittedCounterDelta), 4U);
  EXPECT_EQ(h.metrics.get(Metric::kScheduleMissing), 1U);
  EXPECT_EQ(h.metrics.get(Metric::kPermanentErrors), 1U);
  EXPECT_EQ(h.metrics.get_gauge(Metric::kReadyState), 0);
}

TEST(Flusher, DropsReshardingBucketWithoutCounterWrites) {
  TestHarness h(4);
  auto fl = h.make_flusher();
  const BucketId bucket{.tenant = "", .instance = "b-resharding"};
  seed_control(h.pools, bucket,
               BucketControl{
                   .bucket_name = "reshard-bucket",
                   .shard_version = 1,
                   .num_shards = 65536,
                   .reshard_status = std::string(kControlStatusResharding),
                   .target_num_shards = 131072,
                   .deleted_day = std::nullopt,
               });

  const ObjectId obj_a{.bucket = bucket, .storage_key = make_key("blocked-file")};
  DeltaBatch batch{{obj_a, DeltaEntry{.bucket_name = "reshard-bucket", .count = 10}}};
  ASSERT_TRUE(fl.flush_batch(batch, {}).has_value());
  EXPECT_EQ(h.counter->faults.calls(FakeOp::Swap), 0U);
  EXPECT_EQ(h.metrics.get(Metric::kDroppedDeltasBlockedBucket), 10U);
  EXPECT_TRUE(batch.empty());
}

TEST(Flusher, RetriesTransientControlReadAndCommitsDelta) {
  TestHarness h(5);
  auto fl = h.make_flusher();
  const BucketId bucket{.tenant = "", .instance = "b-transient"};
  seed_active(h.pools, bucket, "transient-bucket");

  const std::string key_a = make_key("file1.dat");
  const ObjectId obj_a{.bucket = bucket, .storage_key = key_a};
  const std::string oid_a =
      counter_oid("", "b-transient", 0, h.cfg.ingress_id, object_shard_id(djb32(key_a), 65536));
  h.pools.set(FakePool::Counter, oid_a, key_a, "100");

  h.control->faults.set_hook(FakeOp::Read,
                             [](std::size_t n, const FakeCall&) -> Result<FakeAction> {
                               if (n <= 2) {
                                 return fail(ErrorKind::kTransient, "temporary control read error");
                               }
                               return FakeAction::Proceed;
                             });

  DeltaBatch batch{{obj_a, DeltaEntry{.bucket_name = "transient-bucket", .count = 7}}};
  ASSERT_TRUE(fl.flush_batch(batch, {}).has_value());
  EXPECT_EQ(h.metrics.get(Metric::kDroppedDeltasBlockedBucket), 0U);
  EXPECT_EQ(h.metrics.get(Metric::kCompletedBatches), 1U);
  EXPECT_EQ(get_counter(h.pools, oid_a, key_a), 107);
  EXPECT_EQ(h.control->faults.calls(FakeOp::Read), 3U);
}

TEST(Flusher, PermanentCounterReadMarksUnhealthyAndReturnsError) {
  TestHarness h(6);
  h.metrics.set_gauge(Metric::kReadyState, 1);
  auto fl = h.make_flusher();
  const BucketId bucket{.tenant = "", .instance = "b-perm"};
  seed_active(h.pools, bucket, "perm-bucket");

  h.counter->faults.set_hook(FakeOp::Read, [](std::size_t, const FakeCall&) {
    return fail(ErrorKind::kPermanent, "permission denied");
  });

  DeltaBatch batch{
      {ObjectId{.bucket = bucket, .storage_key = make_key("perm.dat")},
       DeltaEntry{.bucket_name = "perm-bucket", .count = 7}},
  };
  const auto res = fl.flush_batch(batch, {});
  ASSERT_FALSE(res.has_value());
  EXPECT_EQ(res.error().kind, ErrorKind::kPermanent);
  EXPECT_EQ(res.error().phase, "counter_read");
  EXPECT_EQ(h.metrics.get(Metric::kPermanentErrors), 1U);
  EXPECT_EQ(h.metrics.get_gauge(Metric::kReadyState), 0);
}

TEST(Flusher, InvalidCounterResetsWithoutDoubleAddingAfterLostReply) {
  TestHarness h(7);
  auto fl = h.make_flusher();
  const BucketId bucket{.tenant = "", .instance = "b-invalid-cnt"};
  seed_active(h.pools, bucket, "b-invalid-name");

  const std::string key_a = make_key("invalid.dat");
  const ObjectId obj_a{.bucket = bucket, .storage_key = key_a};
  const std::string oid_a =
      counter_oid("", "b-invalid-cnt", 0, h.cfg.ingress_id, object_shard_id(djb32(key_a), 65536));
  h.pools.set(FakePool::Counter, oid_a, key_a, "00123_invalid");

  h.counter->faults.set_hook(FakeOp::Swap,
                             [](std::size_t n, const FakeCall&) -> Result<FakeAction> {
                               return n == 1 ? FakeAction::LoseReply : FakeAction::Proceed;
                             });

  DeltaBatch batch1{{obj_a, DeltaEntry{.bucket_name = "b-invalid-name", .count = 7}}};
  ASSERT_TRUE(fl.flush_batch(batch1, {}).has_value());
  EXPECT_EQ(get_counter(h.pools, oid_a, key_a), 7);
  EXPECT_EQ(h.metrics.get(Metric::kInvalidCounterResets), 1U);
  EXPECT_EQ(h.metrics.get(Metric::kSetUnknownApplied), 1U);

  DeltaBatch batch2{{obj_a, DeltaEntry{.bucket_name = "b-invalid-name", .count = 5}}};
  ASSERT_TRUE(fl.flush_batch(batch2, {}).has_value());
  EXPECT_EQ(get_counter(h.pools, oid_a, key_a), 12);
}

TEST(Flusher, EmptyExistingCounterIsTreatedAsInvalidAndReplaced) {
  TestHarness h(8);
  auto fl = h.make_flusher();
  const BucketId bucket{.tenant = "", .instance = "b-empty-cnt"};
  seed_active(h.pools, bucket, "b-empty-name");

  const std::string key_a = make_key("empty.dat");
  const ObjectId obj_a{.bucket = bucket, .storage_key = key_a};
  const std::string oid_a =
      counter_oid("", "b-empty-cnt", 0, h.cfg.ingress_id, object_shard_id(djb32(key_a), 65536));
  h.pools.set(FakePool::Counter, oid_a, key_a, "");

  std::string observed_expected = "unset";
  h.counter->faults.set_hook(FakeOp::Swap,
                             [&](std::size_t, const FakeCall& call) -> Result<FakeAction> {
                               observed_expected = call.updates[0].expected;
                               return FakeAction::Proceed;
                             });

  DeltaBatch batch{{obj_a, DeltaEntry{.bucket_name = "b-empty-name", .count = 3}}};
  ASSERT_TRUE(fl.flush_batch(batch, {}).has_value());
  EXPECT_EQ(observed_expected, "");
  EXPECT_EQ(h.metrics.get(Metric::kInvalidCounterResets), 1U);
  EXPECT_EQ(get_counter(h.pools, oid_a, key_a), 3);
}

TEST(Flusher, ReadRetryExhaustedDropsUnreadChunkWithoutWrites) {
  TestHarness h(10);
  h.cfg.counter_read_max_attempts = 3;
  h.cfg.counter_read_max_elapsed_ms = 50;
  auto fl = h.make_flusher();
  const BucketId bucket{.tenant = "", .instance = "b-read-exhaust"};
  seed_active(h.pools, bucket, "b-read-exhaust");

  h.counter->faults.set_hook(FakeOp::Read, [](std::size_t, const FakeCall&) {
    return fail(ErrorKind::kTransient, "read timeout");
  });

  DeltaBatch batch{
      {ObjectId{.bucket = bucket, .storage_key = make_key("file1.txt")},
       DeltaEntry{.bucket_name = "b-read-exhaust", .count = 7}},
  };
  ASSERT_TRUE(fl.flush_batch(batch, {}).has_value());
  EXPECT_EQ(h.metrics.get(Metric::kReadRetryExhausted), 1U);
  EXPECT_EQ(h.metrics.get(Metric::kDroppedDeltaRead), 7U);
  EXPECT_EQ(h.counter->faults.calls(FakeOp::Swap), 0U);
  EXPECT_EQ(h.schedule->faults.calls(FakeOp::Insert), 0U);
  EXPECT_TRUE(batch.empty());
}

TEST(Flusher, SetTransientExhaustionDropsChunkAndReleasesPreparedGauge) {
  TestHarness h(11);
  h.cfg.counter_set_max_attempts = 3;
  h.cfg.counter_set_max_elapsed_ms = 50;
  auto fl = h.make_flusher();
  const BucketId bucket{.tenant = "", .instance = "b-set-exhaust"};
  seed_active(h.pools, bucket, "b-set-exhaust");

  h.counter->faults.set_hook(FakeOp::Swap, [](std::size_t, const FakeCall&) {
    return fail(ErrorKind::kTransient, "not applied");
  });

  DeltaBatch batch{
      {ObjectId{.bucket = bucket, .storage_key = make_key("file2.txt")},
       DeltaEntry{.bucket_name = "b-set-exhaust", .count = 9}},
  };
  ASSERT_TRUE(fl.flush_batch(batch, {}).has_value());
  EXPECT_EQ(h.metrics.get(Metric::kSetRetryExhausted), 1U);
  EXPECT_EQ(h.metrics.get(Metric::kDroppedDeltaSet), 9U);
  EXPECT_EQ(h.metrics.get_gauge(Metric::kPendingPreparedChunks), 0);
  EXPECT_EQ(h.schedule->faults.calls(FakeOp::Insert), 0U);
  EXPECT_TRUE(batch.empty());
}

TEST(Flusher, UnknownOutcomeWithFailedReadbackMarksUnhealthyAndHoldsPrepared) {
  TestHarness h(12);
  h.metrics.set_gauge(Metric::kReadyState, 1);
  auto fl = h.make_flusher();
  const BucketId bucket{.tenant = "", .instance = "b-set-unknown"};
  seed_active(h.pools, bucket, "b-set-unknown");

  h.counter->faults.set_hook(FakeOp::Swap, [](std::size_t, const FakeCall&) {
    return fail(ErrorKind::kUnknownOutcome, "write reply lost");
  });
  h.counter->faults.set_hook(FakeOp::Read,
                             [](std::size_t n, const FakeCall&) -> Result<FakeAction> {
                               if (n > 1) {
                                 return fail(ErrorKind::kPermanent, "readback denied");
                               }
                               return FakeAction::Proceed;
                             });

  DeltaBatch batch{
      {ObjectId{.bucket = bucket, .storage_key = make_key("file3.txt")},
       DeltaEntry{.bucket_name = "b-set-unknown", .count = 4}},
  };
  const auto res = fl.flush_batch(batch, {});
  ASSERT_FALSE(res.has_value());
  EXPECT_EQ(res.error().kind, ErrorKind::kUnknownOutcome);
  EXPECT_EQ(h.metrics.get(Metric::kSetUnknown), 1U);
  EXPECT_EQ(h.metrics.get(Metric::kUnresolvedDelta), 4U);
  EXPECT_EQ(h.metrics.get_gauge(Metric::kReadyState), 0);
  EXPECT_EQ(h.metrics.get_gauge(Metric::kPendingPreparedChunks), 1);
  EXPECT_TRUE(batch.empty());

  fl.release_prepared_chunks();
  EXPECT_EQ(h.metrics.get_gauge(Metric::kPendingPreparedChunks), 0);
}

TEST(Flusher, ControlRetryExhaustedDropsOnlyFailingBucket) {
  TestHarness h(14);
  h.cfg.control_max_attempts = 2;
  h.cfg.control_max_elapsed_ms = 50;
  auto fl = h.make_flusher();

  const BucketId b_fail{.tenant = "", .instance = "b-fail"};
  const BucketId b_ok{.tenant = "", .instance = "b-ok"};
  seed_active(h.pools, b_ok, "b-ok");

  h.control->faults.set_hook(FakeOp::Read,
                             [](std::size_t, const FakeCall& call) -> Result<FakeAction> {
                               if (call.oid == control_oid("", "b-fail")) {
                                 return fail(ErrorKind::kTransient, "bucket control unreachable");
                               }
                               return FakeAction::Proceed;
                             });

  DeltaBatch batch{
      {ObjectId{.bucket = b_fail, .storage_key = make_key("f1.txt")},
       DeltaEntry{.bucket_name = "b-fail", .count = 10}},
      {ObjectId{.bucket = b_ok, .storage_key = make_key("f2.txt")},
       DeltaEntry{.bucket_name = "b-ok", .count = 20}},
  };
  ASSERT_TRUE(fl.flush_batch(batch, {}).has_value());
  EXPECT_EQ(h.metrics.get(Metric::kControlRetryExhausted), 1U);
  EXPECT_EQ(h.metrics.get(Metric::kDroppedDeltaControl), 10U);
  EXPECT_EQ(h.metrics.get(Metric::kCommittedCounterDelta), 20U);
}

TEST(Flusher, CancellationSemanticsAcrossPhases) {
  const BucketId bucket{.tenant = "t", .instance = "b1"};
  const std::string key = make_key("f1.txt");
  const ObjectId obj{.bucket = bucket, .storage_key = key};

  // 1. Pre-cancelled: zero store calls, batch retained.
  {
    TestHarness h(1);
    auto fl = h.make_flusher();
    std::stop_source stop;
    stop.request_stop();
    DeltaBatch batch{{obj, DeltaEntry{.bucket_name = "b1", .count = 15}}};
    const auto res = fl.flush_batch(batch, stop.get_token());
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(res.error().kind, ErrorKind::kCancelled);
    EXPECT_EQ(h.control->faults.calls(FakeOp::Read), 0U);
    EXPECT_EQ(h.counter->faults.calls(FakeOp::Read), 0U);
    EXPECT_EQ(h.counter->faults.calls(FakeOp::Swap), 0U);
    EXPECT_EQ(batch.at(obj).count, 15);
  }

  // 2. Cancelled during read: CAS never starts, batch retained.
  {
    TestHarness h(1);
    seed_active(h.pools, bucket, "b1");
    auto fl = h.make_flusher();
    std::stop_source stop;
    h.counter->faults.set_hook(FakeOp::Read, [&](std::size_t, const FakeCall&) {
      stop.request_stop();
      return FakeAction::Proceed;
    });
    DeltaBatch batch{{obj, DeltaEntry{.bucket_name = "b1", .count = 25}}};
    const auto res = fl.flush_batch(batch, stop.get_token());
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(res.error().kind, ErrorKind::kCancelled);
    EXPECT_EQ(h.counter->faults.calls(FakeOp::Swap), 0U);
    EXPECT_EQ(h.metrics.get(Metric::kCommittedCounterDelta), 0U);
    EXPECT_EQ(h.metrics.get_gauge(Metric::kPendingPreparedChunks), 0);
    EXPECT_EQ(batch.at(obj).count, 25);
  }

  // 3. Cancelled after CAS succeeds before schedule: counter committed, schedule_missing = 1.
  {
    TestHarness h(1);
    seed_active(h.pools, bucket, "b1");
    auto fl = h.make_flusher();
    std::stop_source stop;
    h.counter->faults.set_hook(FakeOp::Swap, [&](std::size_t, const FakeCall&) {
      stop.request_stop();
      return FakeAction::Proceed;
    });
    DeltaBatch batch{{obj, DeltaEntry{.bucket_name = "b1", .count = 30}}};
    const auto res = fl.flush_batch(batch, stop.get_token());
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(res.error().kind, ErrorKind::kCancelled);
    EXPECT_EQ(h.metrics.get(Metric::kCommittedCounterDelta), 30U);
    EXPECT_EQ(h.metrics.get(Metric::kScheduleMissing), 1U);
    EXPECT_EQ(h.metrics.get(Metric::kScheduleAttempts), 0U);
    EXPECT_TRUE(batch.empty());
  }
}

}  // namespace
}  // namespace tiering::ingress
