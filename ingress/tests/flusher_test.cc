// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/ingress/flusher.h"

#include <gtest/gtest.h>

#include <atomic>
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
#include <random>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "pipeline_test_support.h"
#include "tiering/bucket_control.h"
#include "tiering/clock.h"
#include "tiering/error.h"
#include "tiering/fake_clock.h"
#include "tiering/fake_pools.h"
#include "tiering/identity.h"
#include "tiering/ingress/config.h"
#include "tiering/ingress/control_cache.h"
#include "tiering/ingress/metrics.h"
#include "tiering/ingress/pipeline.h"
#include "tiering/rados_names.h"
#include "tiering/storage_key.h"
#include "tiering/store.h"

namespace tiering::ingress {
namespace {

using namespace std::chrono_literals;
using test::Gate;
using test::kStart;
using test::make_config;
using test::ShortTempDir;
using test::WaitCounter;

struct TestHarness {
  FakePools pools;
  std::unique_ptr<FakeStore<ControlStore>> control = pools.control();
  std::unique_ptr<FakeStore<CounterStore>> counter = pools.counter();
  std::unique_ptr<FakeStore<ScheduleStore>> schedule = pools.schedule();
  FakeClock clock{kStart};
  Metrics metrics;
  ControlCache cache{clock, metrics};
  Config cfg;

  explicit TestHarness(std::uint32_t ingress_id = 1) {
    cfg.ingress_id = ingress_id;
    cfg.day_seconds = kDefaultDaySeconds;
    cfg.retry_base_ms = 1;
    cfg.retry_max_ms = 5;
  }

  Flusher make_flusher(int worker_id = 0, std::uint64_t seed = 1) {
    return Flusher(worker_id, cfg, *control, *counter, *schedule, cache, metrics, clock, seed);
  }
};

void seed_control(FakePools& pools, const BucketId& bucket, const BucketControl& ctrl) {
  const auto fields = format_bucket_control(ctrl);
  ASSERT_TRUE(fields.has_value());
  const std::string oid = control_oid(bucket.tenant, bucket.instance);
  for (const auto& [k, v] : *fields) {
    pools.set(FakePool::Control, oid, k, v);
  }
}

void seed_active(FakePools& pools, const BucketId& bucket, const std::string& name,
                 std::uint64_t num_shards = 65536, std::uint64_t shard_version = 0) {
  seed_control(pools, bucket,
               BucketControl{
                   .bucket_name = name,
                   .shard_version = shard_version,
                   .num_shards = num_shards,
                   .reshard_status = std::string(kControlStatusActive),
                   .target_num_shards = num_shards,
                   .deleted_day = std::nullopt,
               });
}

std::string make_key(std::string_view name) {
  const auto key = build_storage_key(name, 'u', "");
  EXPECT_TRUE(key.has_value());
  return key.value_or("");
}

std::int64_t get_counter(const FakePools& pools, std::string_view oid, std::string_view key) {
  const auto raw = pools.get(FakePool::Counter, oid, key);
  if (!raw.has_value()) {
    return 0;
  }
  const auto parsed = parse_canonical_int64(*raw);
  EXPECT_TRUE(parsed.has_value()) << "raw counter not canonical: " << *raw;
  return parsed.value_or(0);
}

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

TEST(Flusher, CorruptControlParksWorkerWithoutRetryOrWrites) {
  ShortTempDir tmp("cor");
  Config cfg = make_config(tmp, 1);
  cfg.ingress_id = 53;

  FakePools pools;
  auto ctrl_store = pools.control();
  auto cnt_store = pools.counter();
  auto sch_store = pools.schedule();
  auto* raw_ctrl = ctrl_store.get();
  auto* raw_cnt = cnt_store.get();
  auto* raw_sch = sch_store.get();

  raw_ctrl->faults.set_hook(FakeOp::Read, [](std::size_t, const FakeCall&) {
    return fail(ErrorKind::kInvalid, "missing required control field");
  });

  FakeClock clock(kStart);
  Metrics metrics;
  ControlCache cache(clock, metrics);
  std::vector<std::unique_ptr<BatchSink>> sinks;
  sinks.push_back(
      std::make_unique<Flusher>(0, cfg, *raw_ctrl, *raw_cnt, *raw_sch, cache, metrics, clock, 1));

  Gate parked;
  WaitCounter accepted;
  Gate waiting_workers;
  ManagerHooks hooks;
  hooks.on_event_accepted = [&](int) { accepted.bump(); };
  hooks.on_worker_parked = [&](int) { parked.open(); };
  hooks.on_stop_wait_workers = [&] { waiting_workers.open(); };
  hooks.post_cancel_grace = 2s;

  Manager mgr(cfg, std::move(sinks), metrics, clock, std::move(hooks));
  ASSERT_TRUE(mgr.start().has_value());
  ASSERT_TRUE(mgr.dispatch_event(test::make_event("obj-corrupt.txt", "b-inst", "b-name")));
  ASSERT_TRUE(accepted.wait_for(1, "event accepted"));
  clock.advance(cfg.flush_interval());
  ASSERT_TRUE(parked.wait("worker parked on corrupt control"));

  EXPECT_EQ(metrics.get_gauge(Metric::kParkedWorkers), 1);
  EXPECT_EQ(metrics.get_gauge(Metric::kReadyState), 0);
  EXPECT_EQ(metrics.get(Metric::kPermanentErrors), 2U);
  EXPECT_EQ(raw_ctrl->faults.calls(FakeOp::Read), 1U);
  EXPECT_EQ(raw_cnt->faults.calls(FakeOp::Swap), 0U);
  EXPECT_EQ(raw_sch->faults.calls(FakeOp::Insert), 0U);

  ShutdownResult res;
  std::jthread stopper([&] { res = mgr.stop(50ms); });
  ASSERT_TRUE(waiting_workers.wait("stop waiting"));
  clock.advance(50ms);
  stopper.join();
  EXPECT_TRUE(res.workers_joined);
  EXPECT_FALSE(res.drain_completed);
  EXPECT_EQ(metrics.get(Metric::kShutdownDroppedDelta), 1U);
  EXPECT_EQ(metrics.get_gauge(Metric::kParkedWorkers), 0);
}

TEST(Flusher, RepairNotFoundParksWorkerAndAccountsShutdownDrop) {
  ShortTempDir tmp("rnf");
  Config cfg = make_config(tmp, 1);
  cfg.ingress_id = 60;

  FakePools pools;
  const BucketId bucket{.tenant = "", .instance = "b-inst"};
  seed_active(pools, bucket, "name-old", 1, 1);

  auto ctrl_store = pools.control();
  auto cnt_store = pools.counter();
  auto sch_store = pools.schedule();
  auto* raw_ctrl = ctrl_store.get();
  auto* raw_cnt = cnt_store.get();
  auto* raw_sch = sch_store.get();

  raw_ctrl->faults.set_hook(FakeOp::Rename, [](std::size_t, const FakeCall&) {
    return fail(ErrorKind::kNotFound, "control vanished before repair");
  });

  FakeClock clock(kStart);
  Metrics metrics;
  ControlCache cache(clock, metrics);
  std::vector<std::unique_ptr<BatchSink>> sinks;
  sinks.push_back(
      std::make_unique<Flusher>(0, cfg, *raw_ctrl, *raw_cnt, *raw_sch, cache, metrics, clock, 1));

  Gate parked;
  WaitCounter accepted;
  Gate waiting_workers;
  ManagerHooks hooks;
  hooks.on_event_accepted = [&](int) { accepted.bump(); };
  hooks.on_worker_parked = [&](int) { parked.open(); };
  hooks.on_stop_wait_workers = [&] { waiting_workers.open(); };
  hooks.post_cancel_grace = 2s;

  Manager mgr(cfg, std::move(sinks), metrics, clock, std::move(hooks));
  ASSERT_TRUE(mgr.start().has_value());
  ASSERT_TRUE(mgr.dispatch_event(test::make_event("key1.txt", "b-inst", "name-new")));
  ASSERT_TRUE(accepted.wait_for(1, "event accepted"));
  clock.advance(cfg.flush_interval());
  ASSERT_TRUE(parked.wait("worker parked on repair ENOENT"));

  EXPECT_EQ(metrics.get_gauge(Metric::kParkedWorkers), 1);
  EXPECT_EQ(metrics.get_gauge(Metric::kReadyState), 0);
  // Matches Go: cache (1) + flusher (1) + flush worker park (1) = 3.
  EXPECT_EQ(metrics.get(Metric::kPermanentErrors), 3U);
  EXPECT_EQ(raw_cnt->faults.calls(FakeOp::Swap), 0U);

  ShutdownResult res;
  std::jthread stopper([&] { res = mgr.stop(50ms); });
  ASSERT_TRUE(waiting_workers.wait("stop waiting"));
  clock.advance(50ms);
  stopper.join();
  EXPECT_TRUE(res.workers_joined);
  EXPECT_EQ(metrics.get(Metric::kShutdownDroppedDelta), 1U);
  EXPECT_EQ(metrics.get_gauge(Metric::kParkedWorkers), 0);
}

TEST(Flusher, NameMismatchValidRepairFlushesSuccessfully) {
  ShortTempDir tmp("nmr");
  Config cfg = make_config(tmp, 1);
  cfg.ingress_id = 62;

  FakePools pools;
  const BucketId bucket{.tenant = "", .instance = "b-inst"};
  seed_active(pools, bucket, "b-stale-name", 1, 1);

  auto ctrl_store = pools.control();
  auto cnt_store = pools.counter();
  auto sch_store = pools.schedule();

  FakeClock clock(kStart);
  Metrics metrics;
  ControlCache cache(clock, metrics);
  std::vector<std::unique_ptr<BatchSink>> sinks;
  sinks.push_back(std::make_unique<Flusher>(0, cfg, *ctrl_store, *cnt_store, *sch_store, cache,
                                            metrics, clock, 1));

  WaitCounter accepted;
  ManagerHooks hooks;
  hooks.on_event_accepted = [&](int) { accepted.bump(); };

  Gate committed;
  sch_store->faults.set_hook(FakeOp::Insert, [&](std::size_t, const FakeCall&) {
    committed.open();
    return FakeAction::Proceed;
  });
  hooks.on_worker_parked = [&](int) { ADD_FAILURE() << "worker parked unexpectedly"; };
  Manager mgr(cfg, std::move(sinks), metrics, clock, std::move(hooks));
  ASSERT_TRUE(mgr.start().has_value());
  ASSERT_TRUE(mgr.dispatch_event(test::make_event("k-rep.txt", "b-inst", "b-authoritative-name")));
  ASSERT_TRUE(accepted.wait_for(1, "event accepted"));
  clock.advance(cfg.flush_interval());
  ASSERT_TRUE(committed.wait("counter committed"));
  EXPECT_EQ(metrics.get_gauge(Metric::kReadyState), 1);
  ASSERT_TRUE(mgr.stop(2s).state == ShutdownState::kClean);

  EXPECT_EQ(metrics.get(Metric::kCommittedCounterDelta), 1U);
  EXPECT_EQ(metrics.get_gauge(Metric::kParkedWorkers), 0);
  EXPECT_EQ(metrics.get(Metric::kPermanentErrors), 0U);
  EXPECT_EQ(pools.get(FakePool::Control, control_oid("", "b-inst"), kControlKeyBucketName),
            "b-authoritative-name");
}

TEST(Flusher, ReleasePreparedChunksCalledWhenWorkerUnparks) {
  ShortTempDir tmp("rpc");
  Config cfg = make_config(tmp, 1);
  cfg.ingress_id = 70;

  FakePools pools;
  const BucketId bucket{.tenant = "", .instance = "b-rpc"};
  seed_active(pools, bucket, "b-rpc", 1);

  auto ctrl_store = pools.control();
  auto cnt_store = pools.counter();
  auto sch_store = pools.schedule();
  cnt_store->faults.set_hook(FakeOp::Swap, [](std::size_t, const FakeCall&) {
    return fail(ErrorKind::kPermanent, "disk failed");
  });

  FakeClock clock(kStart);
  Metrics metrics;
  ControlCache cache(clock, metrics);
  std::vector<std::unique_ptr<BatchSink>> sinks;
  sinks.push_back(std::make_unique<Flusher>(0, cfg, *ctrl_store, *cnt_store, *sch_store, cache,
                                            metrics, clock, 1));

  Gate parked;
  WaitCounter accepted;
  Gate waiting_workers;
  ManagerHooks hooks;
  hooks.on_event_accepted = [&](int) { accepted.bump(); };
  hooks.on_worker_parked = [&](int) { parked.open(); };
  hooks.on_stop_wait_workers = [&] { waiting_workers.open(); };
  hooks.post_cancel_grace = 2s;

  Manager mgr(cfg, std::move(sinks), metrics, clock, std::move(hooks));
  ASSERT_TRUE(mgr.start().has_value());
  ASSERT_TRUE(mgr.dispatch_event(test::make_event("k.txt", "b-rpc", "b-rpc")));
  ASSERT_TRUE(accepted.wait_for(1, "event accepted"));
  clock.advance(cfg.flush_interval());
  ASSERT_TRUE(parked.wait("worker parked"));
  EXPECT_EQ(metrics.get_gauge(Metric::kPendingPreparedChunks), 1);

  ShutdownResult res;
  std::jthread stopper([&] { res = mgr.stop(50ms); });
  ASSERT_TRUE(waiting_workers.wait("stop waiting"));
  clock.advance(50ms);
  stopper.join();
  EXPECT_EQ(metrics.get_gauge(Metric::kPendingPreparedChunks), 0);
  EXPECT_EQ(metrics.get(Metric::kShutdownDroppedDelta), 1U);
}

TEST(Flusher, RandomizedFaultsPreserveDeltaConservationAndCounterTotals) {
  for (std::uint64_t seed = 1; seed <= 12; ++seed) {
    for (const bool inject_stop : {false, true}) {
      SCOPED_TRACE("seed=" + std::to_string(seed) + " stop=" + std::to_string(inject_stop));
      TestHarness h(99);
      h.cfg.batch_max_keys = 3;
      h.cfg.control_max_attempts = 4;
      h.cfg.counter_read_max_attempts = 4;
      h.cfg.counter_set_max_attempts = 4;
      h.cfg.counter_cas_conflict_max_attempts = 3;
      h.cfg.schedule_max_attempts = 3;
      ShortTempDir tmp("fault");
      h.cfg.socket_path = (tmp.path() / "access.sock").string();
      h.cfg.lock_path = (tmp.path() / "lock").string();
      h.cfg.worker_shard_cnt = 1;
      h.cfg.flush_interval_ms = 60000;
      // Include a mixed overflow and conflict round alongside the random failures.
      const bool mixed = seed == 1 && !inject_stop;
      using Totals = std::map<std::pair<std::string, std::string>, std::int64_t>;
      Totals expected;
      Totals deltas;
      std::uint64_t applied = 0;
      bool last_swap_applied = false;
      const auto full_oid = counter_oid("", "b-0", 0, h.cfg.ingress_id, 0);
      if (mixed) {
        const auto max = std::numeric_limits<std::int64_t>::max();
        h.pools.set(FakePool::Counter, full_oid, "k-0", std::to_string(max));
        expected[{full_oid, "k-0"}] = max;
      }

      std::mt19937_64 prng(seed * 1009ULL + (inject_stop ? 1ULL : 0ULL));
      std::uniform_int_distribution<int> pct(0, 99);
      std::stop_source stop;
      std::atomic<std::size_t> op_count = 0;
      const std::size_t stop_at = inject_stop ? (1U + (prng() % 20U)) : 0U;

      auto maybe_stop = [&] {
        const std::size_t cur = ++op_count;
        if (inject_stop && cur == stop_at) {
          stop.request_stop();
        }
      };

      h.control->faults.set_hook(FakeOp::Read,
                                 [&](std::size_t, const FakeCall&) -> Result<FakeAction> {
                                   maybe_stop();
                                   if (mixed) {
                                     return FakeAction::Proceed;
                                   }
                                   const int roll = pct(prng);
                                   if (roll < 20) {
                                     return fail(ErrorKind::kTransient, "ctrl read transient");
                                   }
                                   if (roll < 25) {
                                     return FakeAction::LoseReply;
                                   }
                                   return FakeAction::Proceed;
                                 });
      h.control->faults.set_hook(FakeOp::Create,
                                 [&](std::size_t, const FakeCall&) -> Result<FakeAction> {
                                   maybe_stop();
                                   const int roll = pct(prng);
                                   if (roll < 20) {
                                     return fail(ErrorKind::kTransient, "ctrl create transient");
                                   }
                                   if (roll < 30) {
                                     return FakeAction::LoseReply;
                                   }
                                   return FakeAction::Proceed;
                                 });
      h.control->faults.set_hook(
          FakeOp::Rename, [&](std::size_t, const FakeCall&) -> Result<FakeAction> {
            maybe_stop();
            const int roll = pct(prng);
            if (!mixed && roll < 20) {
              return fail(ErrorKind::kTransient, "rename transient");
            }
            return roll < 30 && !mixed ? FakeAction::LoseReply : FakeAction::Proceed;
          });
      h.counter->faults.set_hook(FakeOp::Read,
                                 [&](std::size_t n, const FakeCall&) -> Result<FakeAction> {
                                   maybe_stop();
                                   if (mixed && n >= 2 && n <= 5) {
                                     return fail(ErrorKind::kTransient, "conflict reread");
                                   }
                                   if (mixed) {
                                     return FakeAction::Proceed;
                                   }
                                   const int roll = pct(prng);
                                   if (roll < 20) {
                                     return fail(ErrorKind::kTransient, "cnt read transient");
                                   }
                                   if (roll < 25) {
                                     return FakeAction::LoseReply;
                                   }
                                   return FakeAction::Proceed;
                                 });
      h.counter->faults.set_hook(
          FakeOp::Swap, [&](std::size_t n, const FakeCall& call) -> Result<FakeAction> {
            maybe_stop();
            last_swap_applied = false;
            if (mixed && n == 1) {
              return fail(ErrorKind::kConflict, "conflict");
            }
            const int roll = pct(prng);
            if (roll < 20) {
              return fail(ErrorKind::kTransient, "cnt swap transient");
            }
            if (roll >= 40 && roll < 50) {
              return fail(ErrorKind::kUnknownOutcome, "cnt swap unknown before apply");
            }
            for (const auto& update : call.updates) {
              const auto id = std::make_pair(std::string(call.oid), std::string(update.key));
              EXPECT_FALSE(expected.contains(id));
              expected[id] = deltas.at(id);
              applied += static_cast<std::uint64_t>(expected[id]);
              last_swap_applied = true;
            }
            return roll < 40 ? FakeAction::LoseReply : FakeAction::Proceed;
          });
      h.schedule->faults.set_hook(FakeOp::Insert,
                                  [&](std::size_t, const FakeCall&) -> Result<FakeAction> {
                                    maybe_stop();
                                    const int roll = pct(prng);
                                    if (roll < 25) {
                                      return fail(ErrorKind::kTransient, "sched transient");
                                    }
                                    if (roll < 40) {
                                      return FakeAction::LoseReply;
                                    }
                                    return FakeAction::Proceed;
                                  });

      std::vector<std::unique_ptr<BatchSink>> sinks;
      sinks.push_back(std::make_unique<Flusher>(0, h.cfg, *h.control, *h.counter, *h.schedule,
                                                h.cache, h.metrics, h.clock, seed));
      ManagerHooks hooks;
      hooks.on_worker_parked = [&](int) { stop.request_stop(); };
      Manager mgr(h.cfg, std::move(sinks), h.metrics, h.clock, std::move(hooks));
      ASSERT_TRUE(mgr.start(stop.get_token()).has_value());
      std::uint64_t accepted = 0;
      for (int b = 0; b < 4; ++b) {
        const BucketId bucket{.tenant = "", .instance = "b-" + std::to_string(b)};
        const auto name = "bucket-" + std::to_string(b);
        if (b != 3) {
          seed_active(h.pools, bucket, b == 1 ? "stale" : name, 1);
        }
        for (int k = 0; k < 4; ++k) {
          const auto key = "k-" + std::to_string(k);
          const auto shard = b == 3 ? object_shard_id(djb32(key), kBootstrapNumShards) : 0;
          const auto oid = counter_oid("", bucket.instance, 0, h.cfg.ingress_id, shard);
          const auto delta = 1 + static_cast<std::int64_t>(prng() % 5);
          deltas[{oid, key}] = delta;
          for (std::int64_t i = 0; i < delta; ++i) {
            ASSERT_TRUE(mgr.dispatch_event(test::make_event(key, bucket.instance, name)));
            ++accepted;
          }
        }
      }
      ASSERT_TRUE(mgr.stop(10s).workers_joined);
      const MetricsSnapshot snap = h.metrics.snapshot();
      const std::uint64_t drops =
          snap.get(Metric::kDroppedDeltaControl) + snap.get(Metric::kDroppedDeltasBlockedBucket) +
          snap.get(Metric::kDroppedDeltasDeletedBucket) + snap.get(Metric::kDroppedDeltaRead) +
          snap.get(Metric::kDroppedDeltaSet) + snap.get(Metric::kDroppedDeltaConflict) +
          snap.get(Metric::kInvalidCounterDeltaDropped);
      const std::uint64_t committed = snap.get(Metric::kCommittedCounterDelta);
      const std::uint64_t unresolved = snap.get(Metric::kUnresolvedDelta);

      EXPECT_EQ(accepted, snap.get(Metric::kValidEvents));
      EXPECT_EQ(accepted, committed + drops + unresolved + snap.get(Metric::kShutdownDroppedDelta));
      EXPECT_EQ(snap.get_gauge(Metric::kPendingPreparedChunks), 0);
      Totals persisted;
      for (const auto& oid : h.pools.names(FakePool::Counter)) {
        std::string after;
        for (;;) {
          const auto page = h.counter->read_page(oid, after, 64);
          ASSERT_TRUE(page.has_value());
          for (const auto& kv : page->entries) {
            const auto parsed = parse_canonical_int64(kv.value);
            ASSERT_TRUE(parsed.has_value());
            persisted[{oid, kv.key}] = *parsed;
            after = kv.key;
          }
          if (!page->more) {
            break;
          }
        }
      }
      EXPECT_EQ(persisted, expected);
      // An unresolved swap parks the worker, so it is always the final swap.
      EXPECT_EQ(applied, committed + (last_swap_applied ? unresolved : 0U));
    }
  }
}

TEST(Flusher, ConcurrentFlushersShareOneControlCacheCleanly) {
  FakePools pools;
  FakeClock clock(kStart);
  Metrics metrics;
  ControlCache cache(clock, metrics);

  Config cfg;
  cfg.ingress_id = 5;
  cfg.day_seconds = kDefaultDaySeconds;
  cfg.retry_base_ms = 1;
  cfg.retry_max_ms = 5;

  constexpr int kBuckets = 8;
  constexpr int kKeysPerBucket = 10;

  std::vector<std::jthread> threads;
  threads.reserve(4);
  for (int worker = 0; worker < 4; ++worker) {
    threads.emplace_back([&, worker] {
      auto ctrl = pools.control();
      auto cnt = pools.counter();
      auto sch = pools.schedule();
      Flusher fl(worker, cfg, *ctrl, *cnt, *sch, cache, metrics, clock,
                 static_cast<std::uint64_t>(worker + 1));

      for (int round = 0; round < 3; ++round) {
        DeltaBatch batch;
        for (int b = 0; b < kBuckets; ++b) {
          const BucketId bucket{.tenant = "t", .instance = "b-" + std::to_string(b)};
          for (int k = 0; k < kKeysPerBucket; ++k) {
            const std::string key =
                make_key("w" + std::to_string(worker) + "-k" + std::to_string(k));
            batch.emplace(ObjectId{.bucket = bucket, .storage_key = key},
                          DeltaEntry{.bucket_name = "bucket-" + std::to_string(b), .count = 2});
          }
        }
        ASSERT_TRUE(fl.flush_batch(batch, {}).has_value());
        EXPECT_TRUE(batch.empty());
      }
    });
  }
  threads.clear();

  const std::uint64_t expected_total = std::uint64_t{4} * 3U * kBuckets * kKeysPerBucket * 2U;
  EXPECT_EQ(metrics.get(Metric::kCommittedCounterDelta), expected_total);
  EXPECT_EQ(cache.size(), static_cast<std::size_t>(kBuckets));
  EXPECT_EQ(metrics.get(Metric::kControlCreateAttempts), static_cast<std::uint64_t>(kBuckets));
}

}  // namespace
}  // namespace tiering::ingress
