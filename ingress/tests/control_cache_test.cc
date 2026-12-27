// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/ingress/control_cache.h"

#include <gtest/gtest.h>

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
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
#include "tiering/ingress/metrics.h"
#include "tiering/ingress/retry.h"
#include "tiering/rados_names.h"
#include "tiering/store.h"

namespace tiering::ingress {
namespace {

using namespace std::chrono_literals;

constexpr WallTime kStart{1'700'000'000s};

void seed_control(FakePools& pools, const BucketId& bucket, const BucketControl& ctrl) {
  const auto fields = format_bucket_control(ctrl);
  ASSERT_TRUE(fields.has_value());
  const std::string oid = control_oid(bucket.tenant, bucket.instance);
  for (const auto& [k, v] : *fields) {
    pools.set(FakePool::Control, oid, k, v);
  }
}

RetryBudget default_budget(Clock& clock, int max_attempts = 5,
                           std::chrono::nanoseconds max_elapsed = 10s,
                           std::chrono::nanoseconds base = 100ms,
                           std::chrono::nanoseconds max_backoff = 5s) {
  return RetryBudget(clock, max_attempts, max_elapsed, base, max_backoff);
}

TEST(ControlCache, AutoBootstrapsMissingControlAndCachesResult) {
  FakePools pools;
  auto store = pools.control();
  FakeClock clock(kStart);
  Metrics metrics;
  ControlCache cache(clock, metrics);

  const BucketId b1{.tenant = "t1", .instance = "b1"};
  auto budget = default_budget(clock);
  const auto res = cache.resolve(*store, b1, "my-bucket", budget, {}, {});
  ASSERT_TRUE(res.has_value());
  EXPECT_EQ(res->status, ResolutionStatus::kReady);
  EXPECT_EQ(res->control.bucket_name, "my-bucket");
  EXPECT_EQ(res->control.shard_version, 0U);
  EXPECT_EQ(res->control.num_shards, 65536U);
  EXPECT_EQ(res->control.reshard_status, "ACTIVE");
  EXPECT_EQ(res->control.target_num_shards, 65536U);
  EXPECT_EQ(store->faults.calls(FakeOp::Read), 1U);
  EXPECT_EQ(store->faults.calls(FakeOp::Create), 1U);
  // ENOENT transitions straight to create without sleeping.
  EXPECT_EQ(clock.steady_now(), SteadyTime{});
  EXPECT_EQ(metrics.get(Metric::kControlCacheMisses), 1U);
  EXPECT_EQ(metrics.get_gauge(Metric::kControlCacheEntries), 1);

  auto budget2 = default_budget(clock);
  const auto res2 = cache.resolve(*store, b1, "my-bucket", budget2, {}, {});
  ASSERT_TRUE(res2.has_value());
  EXPECT_EQ(res2->status, ResolutionStatus::kReady);
  EXPECT_EQ(res2->control.num_shards, 65536U);
  EXPECT_EQ(store->faults.calls(FakeOp::Read), 1U);
  EXPECT_EQ(store->faults.calls(FakeOp::Create), 1U);
  EXPECT_EQ(budget2.attempts(), 0);
  EXPECT_EQ(metrics.get(Metric::kControlCacheHits), 1U);
}

TEST(ControlCache, PreservesExistingControlRecord) {
  FakePools pools;
  auto store = pools.control();
  FakeClock clock(kStart);
  Metrics metrics;
  ControlCache cache(clock, metrics);

  const BucketId b1{.tenant = "", .instance = "existing-inst"};
  seed_control(pools, b1,
               BucketControl{
                   .bucket_name = "existing-bucket",
                   .shard_version = 3,
                   .num_shards = 131072,
                   .reshard_status = "ACTIVE",
                   .target_num_shards = 131072,
                   .deleted_day = std::nullopt,
               });

  auto budget = default_budget(clock);
  const auto res = cache.resolve(*store, b1, "existing-bucket", budget, {}, {});
  ASSERT_TRUE(res.has_value());
  EXPECT_EQ(res->status, ResolutionStatus::kReady);
  EXPECT_EQ(res->control.shard_version, 3U);
  EXPECT_EQ(res->control.num_shards, 131072U);
  EXPECT_EQ(store->faults.calls(FakeOp::Create), 0U);
}

TEST(ControlCache, ReadsBackAfterCreateConflictWithoutSleeping) {
  FakePools pools;
  auto store = pools.control();
  FakeClock clock(kStart);
  Metrics metrics;
  ControlCache cache(clock, metrics);

  const BucketId b1{.tenant = "t", .instance = "race-b"};
  // Initial read sees ENOENT; before create lands, a peer creates the control record.
  store->faults.set_hook(FakeOp::Create, [&](std::size_t, const FakeCall&) -> Result<FakeAction> {
    seed_control(pools, b1,
                 BucketControl{
                     .bucket_name = "race-bucket",
                     .shard_version = 0,
                     .num_shards = 65536,
                     .reshard_status = "ACTIVE",
                     .target_num_shards = 65536,
                     .deleted_day = std::nullopt,
                 });
    return FakeAction::Proceed;
  });

  auto budget = default_budget(clock);
  const auto res = cache.resolve(*store, b1, "race-bucket", budget, {}, {});
  ASSERT_TRUE(res.has_value());
  EXPECT_EQ(res->status, ResolutionStatus::kReady);
  EXPECT_EQ(res->control.num_shards, 65536U);
  EXPECT_EQ(store->faults.calls(FakeOp::Read), 2U);
  EXPECT_EQ(store->faults.calls(FakeOp::Create), 1U);
  EXPECT_EQ(metrics.get(Metric::kControlCreateEexist), 1U);
  EXPECT_EQ(clock.steady_now(), SteadyTime{});
}

TEST(ControlCache, CachesReshardingStatusAndBlocks) {
  FakePools pools;
  auto store = pools.control();
  FakeClock clock(kStart);
  Metrics metrics;
  ControlCache cache(clock, metrics);

  const BucketId b1{.tenant = "", .instance = "resharding-b"};
  seed_control(pools, b1,
               BucketControl{
                   .bucket_name = "resharding-bucket",
                   .shard_version = 1,
                   .num_shards = 65536,
                   .reshard_status = "RESHARDING",
                   .target_num_shards = 131072,
                   .deleted_day = std::nullopt,
               });

  auto budget = default_budget(clock);
  const auto res = cache.resolve(*store, b1, "resharding-bucket", budget, {}, {});
  ASSERT_TRUE(res.has_value());
  EXPECT_EQ(res->status, ResolutionStatus::kResharding);
  EXPECT_EQ(metrics.get(Metric::kControlBlockedResharding), 1U);
  EXPECT_EQ(metrics.get_gauge(Metric::kControlCacheEntries), 1);

  auto budget2 = default_budget(clock);
  const auto res2 = cache.resolve(*store, b1, "resharding-bucket", budget2, {}, {});
  ASSERT_TRUE(res2.has_value());
  EXPECT_EQ(res2->status, ResolutionStatus::kResharding);
  EXPECT_EQ(store->faults.calls(FakeOp::Read), 1U);
  EXPECT_EQ(metrics.get(Metric::kControlCacheHits), 0U);
}

TEST(ControlCache, RepairsNameOnColdWarmAndConflictAndRejectsMissing) {
  FakePools pools;
  auto store = pools.control();
  FakeClock clock(kStart);
  Metrics metrics;
  ControlCache cache(clock, metrics);

  const BucketId b1{.tenant = "", .instance = "inst-repair"};
  seed_control(pools, b1,
               BucketControl{
                   .bucket_name = "old-name",
                   .shard_version = 2,
                   .num_shards = 131072,
                   .reshard_status = "ACTIVE",
                   .target_num_shards = 131072,
                   .deleted_day = std::nullopt,
               });

  // Cold cache mismatch.
  auto b_cold = default_budget(clock);
  const auto res1 = cache.resolve(*store, b1, "new-name", b_cold, {}, {});
  ASSERT_TRUE(res1.has_value());
  EXPECT_EQ(res1->status, ResolutionStatus::kReady);
  EXPECT_EQ(res1->control.bucket_name, "new-name");
  EXPECT_EQ(res1->control.shard_version, 2U);
  EXPECT_EQ(res1->control.num_shards, 131072U);
  EXPECT_EQ(res1->control.reshard_status, "ACTIVE");
  EXPECT_EQ(pools.get(FakePool::Control, control_oid("", "inst-repair"), kControlKeyBucketName),
            "new-name");
  EXPECT_EQ(store->faults.calls(FakeOp::Rename), 1U);

  // Warm cache mismatch.
  auto b_warm = default_budget(clock);
  const auto res2 = cache.resolve(*store, b1, "third-name", b_warm, {}, {});
  ASSERT_TRUE(res2.has_value());
  EXPECT_EQ(res2->status, ResolutionStatus::kReady);
  EXPECT_EQ(res2->control.bucket_name, "third-name");
  EXPECT_EQ(pools.get(FakePool::Control, control_oid("", "inst-repair"), kControlKeyBucketName),
            "third-name");
  EXPECT_EQ(store->faults.calls(FakeOp::Rename), 2U);
  EXPECT_EQ(metrics.get(Metric::kControlCacheHits), 1U);

  // Name repair after EEXIST race.
  const BucketId b2{.tenant = "t", .instance = "inst-eexist-repair"};
  store->faults.set_hook(FakeOp::Create, [&](std::size_t, const FakeCall&) -> Result<FakeAction> {
    seed_control(pools, b2,
                 BucketControl{
                     .bucket_name = "peer-created-old-name",
                     .shard_version = 1,
                     .num_shards = 65536,
                     .reshard_status = "ACTIVE",
                     .target_num_shards = 65536,
                     .deleted_day = std::nullopt,
                 });
    return FakeAction::Proceed;
  });
  auto b_eexist = default_budget(clock);
  const auto res3 = cache.resolve(*store, b2, "my-authoritative-name", b_eexist, {}, {});
  ASSERT_TRUE(res3.has_value());
  EXPECT_EQ(res3->status, ResolutionStatus::kReady);
  EXPECT_EQ(res3->control.bucket_name, "my-authoritative-name");
  EXPECT_EQ(
      pools.get(FakePool::Control, control_oid("t", "inst-eexist-repair"), kControlKeyBucketName),
      "my-authoritative-name");

  // Repair on missing object fails and does not create a partial control record.
  const BucketId missing{.tenant = "none", .instance = "non-existent"};
  const auto repair_err = store->rename(missing, "ghost-bucket");
  ASSERT_FALSE(repair_err.has_value());
  EXPECT_EQ(repair_err.error().kind, ErrorKind::kNotFound);
  EXPECT_FALSE(
      pools.get(FakePool::Control, control_oid("none", "non-existent"), kControlKeyBucketName)
          .has_value());
}

TEST(ControlCache, ValidatesShardBoundsStatusAndBucketName) {
  FakePools pools;
  auto store = pools.control();
  FakeClock clock(kStart);
  Metrics metrics;
  ControlCache cache(clock, metrics);

  // 2^32 shards is accepted.
  const BucketId max_ok{.tenant = "", .instance = "max-shards"};
  seed_control(pools, max_ok,
               BucketControl{
                   .bucket_name = "b-max-shards",
                   .shard_version = 0,
                   .num_shards = kMaxShardCount,
                   .reshard_status = "ACTIVE",
                   .target_num_shards = kMaxShardCount,
                   .deleted_day = std::nullopt,
               });
  auto b1 = default_budget(clock);
  const auto r1 = cache.resolve(*store, max_ok, "b-max-shards", b1, {}, {});
  ASSERT_TRUE(r1.has_value());
  EXPECT_EQ(r1->status, ResolutionStatus::kReady);
  EXPECT_EQ(r1->control.num_shards, kMaxShardCount);

  // Raw invalid records bypass format_bucket_control so we test cache validation directly.
  const auto seed_raw = [&](const BucketId& id, const std::string& name, const std::string& num,
                            const std::string& status, const std::string& target) {
    const std::string oid = control_oid(id.tenant, id.instance);
    pools.set(FakePool::Control, oid, std::string(kControlKeyBucketName), name);
    pools.set(FakePool::Control, oid, std::string(kControlKeyShardVersion), "0");
    pools.set(FakePool::Control, oid, std::string(kControlKeyNumShards), num);
    pools.set(FakePool::Control, oid, std::string(kControlKeyReshardStatus), status);
    pools.set(FakePool::Control, oid, std::string(kControlKeyTargetNumShards), target);
  };

  // 2^32 + 1 shards rejected as permanent (corrupt).
  const BucketId over_shards{.tenant = "", .instance = "overflow-shards"};
  seed_raw(over_shards, "b-overflow", std::to_string(kMaxShardCount + 1), "ACTIVE",
           std::to_string(kMaxShardCount));
  auto b2 = default_budget(clock);
  const auto r2 = cache.resolve(*store, over_shards, "b-overflow", b2, {}, {});
  ASSERT_FALSE(r2.has_value());
  EXPECT_EQ(r2.error().kind, ErrorKind::kPermanent);

  // 0 shards rejected.
  const BucketId zero_shards{.tenant = "", .instance = "zero-shards"};
  seed_raw(zero_shards, "b-zero", "0", "ACTIVE", "65536");
  auto b3 = default_budget(clock);
  const auto r3 = cache.resolve(*store, zero_shards, "b-zero", b3, {}, {});
  ASSERT_FALSE(r3.has_value());
  EXPECT_EQ(r3.error().kind, ErrorKind::kPermanent);

  // Unknown reshard_status rejected and counted in control_invalid.
  const BucketId bad_status{.tenant = "", .instance = "bad-status"};
  seed_raw(bad_status, "b-bad-status", "65536", "UNKNOWN_STATUS", "65536");
  auto b4 = default_budget(clock);
  const auto r4 = cache.resolve(*store, bad_status, "b-bad-status", b4, {}, {});
  ASSERT_FALSE(r4.has_value());
  EXPECT_EQ(r4.error().kind, ErrorKind::kPermanent);
  EXPECT_EQ(r4.error().phase, "control_validate");

  // Bucket name containing 0xFF rejected and cached.
  const BucketId bad_name{.tenant = "", .instance = "bad-name"};
  seed_raw(bad_name, std::string("b\xFFname", 6), "65536", "ACTIVE", "65536");
  auto b5 = default_budget(clock);
  const auto r5 = cache.resolve(*store, bad_name, "b-clean", b5, {}, {});
  ASSERT_FALSE(r5.has_value());
  EXPECT_EQ(r5.error().kind, ErrorKind::kPermanent);
  EXPECT_EQ(r5.error().phase, "control_validate");
  EXPECT_EQ(metrics.get(Metric::kControlInvalid), 2U);

  // Subsequent lookup for cached corrupt record does not re-read the store.
  const std::size_t reads_before = store->faults.calls(FakeOp::Read);
  auto b6 = default_budget(clock);
  const auto r6 = cache.resolve(*store, bad_name, "b-clean", b6, {}, {});
  ASSERT_FALSE(r6.has_value());
  EXPECT_EQ(r6.error().kind, ErrorKind::kPermanent);
  EXPECT_EQ(store->faults.calls(FakeOp::Read), reads_before);
}

// Observe the actual wait so a follower cannot pass by arriving after cancellation or expiry.
struct WaitClock final : Clock {
  mutable FakeClock time{kStart};
  test::WaitCounter waiting;
  bool tick = false;
  bool expire_on_wait = false;

  WallTime now() const override { return time.now(); }

  SteadyTime steady_now() const override {
    const auto sampled = time.steady_now();
    if (tick) {
      time.advance(1ms);
    }
    return sampled;
  }

  bool sleep_for(std::chrono::nanoseconds duration, std::stop_token stop) override {
    return time.sleep_for(duration, stop);
  }

  bool wait_until(std::unique_lock<std::mutex>& lock, std::condition_variable_any& changed,
                  SteadyTime deadline, std::stop_token stop,
                  const std::function<bool()>& ready) override {
    if (tick) {
      EXPECT_EQ(deadline, SteadyTime{} + 20ms);
    }
    if (expire_on_wait) {
      ADD_FAILURE() << "unexpected wait on a completed lookup";
      time.advance(10s);
    }
    waiting.bump();
    return time.wait_until(lock, changed, deadline, stop, ready);
  }
};

TEST(ControlCache, CoalescesConcurrentColdLookupsToOneLeader) {
  FakePools pools;
  WaitClock clock;
  Metrics metrics;
  ControlCache cache(clock, metrics);
  const BucketId bucket{.tenant = "t", .instance = "b-coalesce"};
  test::Gate reading;
  test::Gate release;
  auto leader_store = pools.control();
  leader_store->faults.set_hook(FakeOp::Read, [&](std::size_t, const FakeCall&) {
    reading.open();
    release.wait("release leader");
    return FakeAction::Proceed;
  });
  auto resolve = [&](ControlStore& store) {
    auto budget = default_budget(clock);
    const auto res = cache.resolve(store, bucket, "b-name", budget, {}, {});
    ASSERT_TRUE(res.has_value());
    EXPECT_EQ(res->status, ResolutionStatus::kReady);
    EXPECT_EQ(res->control.bucket_name, "b-name");
  };
  std::jthread leader([&] { resolve(*leader_store); });
  reading.wait("leader read");
  std::vector<std::jthread> followers;
  constexpr int kFollowers = 19;
  followers.reserve(kFollowers);
  for (int i = 0; i < kFollowers; ++i) {
    followers.emplace_back([&] {
      auto store = pools.control();
      resolve(*store);
      EXPECT_EQ(store->faults.calls(FakeOp::Read), 0U);
      EXPECT_EQ(store->faults.calls(FakeOp::Create), 0U);
    });
  }
  clock.waiting.wait_for(kFollowers, "coalesced followers");
  release.open();
  leader.join();
  followers.clear();
  EXPECT_EQ(leader_store->faults.calls(FakeOp::Read), 1U);
  EXPECT_EQ(leader_store->faults.calls(FakeOp::Create), 1U);
}

TEST(ControlCache, SharesBudgetAcrossPhasesAndIsolatesFollowerTimeout) {
  // 1. max_attempts = 1 exhausts after read ENOENT before create.
  {
    FakePools pools;
    auto store = pools.control();
    FakeClock clock(kStart);
    Metrics metrics;
    ControlCache cache(clock, metrics);
    const BucketId b{.tenant = "t", .instance = "b-max1"};
    auto budget = default_budget(clock, 1, 10s, 10ms, 100ms);

    const auto res = cache.resolve(*store, b, "name1", budget, {}, {});
    ASSERT_TRUE(res.has_value());
    EXPECT_EQ(res->status, ResolutionStatus::kBudgetExhausted);
    EXPECT_EQ(store->faults.calls(FakeOp::Read), 1U);
    EXPECT_EQ(store->faults.calls(FakeOp::Create), 0U);
  }

  // 2. Read (ENOENT) -> Create (EEXIST) -> Readback (stale name) -> Rename needs 4 attempts.
  const auto run_shared4 = [&](int max_attempts) {
    FakePools pools;
    auto store = pools.control();
    FakeClock clock(kStart);
    Metrics metrics;
    ControlCache cache(clock, metrics);
    const BucketId b{.tenant = "t", .instance = "b-shared4"};
    store->faults.set_hook(FakeOp::Create, [&](std::size_t, const FakeCall&) -> Result<FakeAction> {
      seed_control(pools, b,
                   BucketControl{
                       .bucket_name = "stale-name",
                       .shard_version = 1,
                       .num_shards = 16,
                       .reshard_status = "ACTIVE",
                       .target_num_shards = 16,
                       .deleted_day = std::nullopt,
                   });
      return FakeAction::Proceed;
    });
    auto budget = default_budget(clock, max_attempts, 10s, 10ms, 100ms);
    auto res = cache.resolve(*store, b, "new-name", budget, {}, {});
    return std::pair{std::move(res), store->faults.calls(FakeOp::Rename)};
  };

  {
    const auto [res3, renames3] = run_shared4(3);
    ASSERT_TRUE(res3.has_value());
    EXPECT_EQ(res3->status, ResolutionStatus::kBudgetExhausted);
    EXPECT_EQ(renames3, 0U);
  }
  {
    const auto [res4, renames4] = run_shared4(4);
    ASSERT_TRUE(res4.has_value());
    EXPECT_EQ(res4->status, ResolutionStatus::kReady);
    EXPECT_EQ(res4->control.bucket_name, "new-name");
    EXPECT_EQ(renames4, 1U);
  }

  // 3. Cache hit consumes 0 attempts.
  {
    FakePools pools;
    auto store = pools.control();
    FakeClock clock(kStart);
    Metrics metrics;
    ControlCache cache(clock, metrics);
    const BucketId b{.tenant = "t", .instance = "b-hit"};
    auto warm = default_budget(clock);
    ASSERT_TRUE(cache.resolve(*store, b, "hit-name", warm, {}, {}).has_value());
    const std::size_t reads_before = store->faults.calls(FakeOp::Read);
    const std::size_t creates_before = store->faults.calls(FakeOp::Create);

    auto hit_budget = default_budget(clock, 1, 10s, 10ms, 100ms);
    const auto hit = cache.resolve(*store, b, "hit-name", hit_budget, {}, {});
    ASSERT_TRUE(hit.has_value());
    EXPECT_EQ(hit->status, ResolutionStatus::kReady);
    EXPECT_EQ(hit_budget.attempts(), 0);
    EXPECT_EQ(store->faults.calls(FakeOp::Read), reads_before);
    EXPECT_EQ(store->faults.calls(FakeOp::Create), creates_before);
  }

  // 4. Follower elapsed budget expires while leader is blocked; leader still completes and caches.
  {
    FakePools pools;
    WaitClock clock;
    Metrics metrics;
    ControlCache cache(clock, metrics);
    const BucketId b{.tenant = "t", .instance = "b-follower-timeout"};

    test::Gate reading;
    test::Gate release;

    auto leader_store = pools.control();
    auto follower_store = pools.control();
    leader_store->faults.set_hook(FakeOp::Read,
                                  [&](std::size_t, const FakeCall&) -> Result<FakeAction> {
                                    reading.open();
                                    release.wait("release leader");
                                    return FakeAction::Proceed;
                                  });

    Result<Resolution> leader_res = Resolution::budget_exhausted();
    Result<Resolution> follower_res = Resolution::budget_exhausted();

    std::jthread leader([&] {
      auto budget = default_budget(clock, 5, 5s, 10ms, 100ms);
      leader_res = cache.resolve(*leader_store, b, "lead-name", budget, {}, {});
    });

    reading.wait("leader read");

    auto follower_budget = default_budget(clock, 5, 20ms, 10ms, 100ms);
    clock.tick = true;
    std::jthread follower([&] {
      follower_res = cache.resolve(*follower_store, b, "lead-name", follower_budget, {}, {});
    });

    // Advance the injected clock past the follower's 20ms budget without real sleeps.
    clock.waiting.wait_for(1, "follower wait");
    clock.time.advance(25ms);
    follower.join();

    release.open();
    leader.join();
    ASSERT_TRUE(follower_res.has_value());
    EXPECT_EQ(follower_res->status, ResolutionStatus::kBudgetExhausted);

    ASSERT_TRUE(leader_res.has_value());
    EXPECT_EQ(leader_res->status, ResolutionStatus::kReady);
    EXPECT_EQ(leader_res->control.bucket_name, "lead-name");

    auto next_budget = default_budget(clock, 1, 10s, 10ms, 100ms);
    const auto cached = cache.resolve(*follower_store, b, "lead-name", next_budget, {}, {});
    ASSERT_TRUE(cached.has_value());
    EXPECT_EQ(cached->status, ResolutionStatus::kReady);
    EXPECT_EQ(next_budget.attempts(), 0);
  }
}

TEST(ControlCache, CachesDeletedAndPurgedStatusesWithoutPermanentError) {
  FakePools pools;
  auto store = pools.control();
  FakeClock clock(kStart);
  Metrics metrics;
  ControlCache cache(clock, metrics);

  const BucketId b_del{.tenant = "t1", .instance = "b-del"};
  const BucketId b_purge{.tenant = "t1", .instance = "b-purge"};

  seed_control(pools, b_del,
               BucketControl{
                   .bucket_name = "b-del",
                   .shard_version = 0,
                   .num_shards = 64,
                   .reshard_status = std::string(kControlStatusDeleted),
                   .target_num_shards = 64,
                   .deleted_day = 20000,
               });
  seed_control(pools, b_purge,
               BucketControl{
                   .bucket_name = "b-purge",
                   .shard_version = 0,
                   .num_shards = 64,
                   .reshard_status = std::string(kControlStatusPurged),
                   .target_num_shards = 64,
                   .deleted_day = 20000,
               });

  auto b1 = default_budget(clock);
  const auto r1 = cache.resolve(*store, b_del, "b-del", b1, {}, {});
  ASSERT_TRUE(r1.has_value());
  EXPECT_EQ(r1->status, ResolutionStatus::kDeleted);

  const std::size_t reads1 = store->faults.calls(FakeOp::Read);
  auto b1_again = default_budget(clock);
  const auto r1_again = cache.resolve(*store, b_del, "b-del", b1_again, {}, {});
  ASSERT_TRUE(r1_again.has_value());
  EXPECT_EQ(r1_again->status, ResolutionStatus::kDeleted);
  EXPECT_EQ(store->faults.calls(FakeOp::Read), reads1);

  auto b2 = default_budget(clock);
  const auto r2 = cache.resolve(*store, b_purge, "b-purge", b2, {}, {});
  ASSERT_TRUE(r2.has_value());
  EXPECT_EQ(r2->status, ResolutionStatus::kDeleted);

  const std::size_t reads2 = store->faults.calls(FakeOp::Read);
  auto b2_again = default_budget(clock);
  const auto r2_again = cache.resolve(*store, b_purge, "b-purge", b2_again, {}, {});
  ASSERT_TRUE(r2_again.has_value());
  EXPECT_EQ(r2_again->status, ResolutionStatus::kDeleted);
  EXPECT_EQ(store->faults.calls(FakeOp::Read), reads2);

  EXPECT_EQ(metrics.get(Metric::kControlDeletedBucket), 2U);
  EXPECT_EQ(metrics.get(Metric::kPermanentErrors), 0U);
}

TEST(ControlCache, ReleasesInflightMarkWhenLeaderFails) {
  FakePools pools;
  auto store = pools.control();
  WaitClock clock;
  Metrics metrics;
  ControlCache cache(clock, metrics);

  const BucketId b{.tenant = "t", .instance = "b-err"};
  store->faults.set_hook(FakeOp::Read, [](std::size_t n, const FakeCall&) -> Result<FakeAction> {
    if (n == 1) {
      return fail(ErrorKind::kPermanent, "permission denied");
    }
    return FakeAction::Proceed;
  });

  // Non-corrupt permanent error is not cached and must clear the in-flight mark.
  auto budget1 = default_budget(clock);
  const auto r1 = cache.resolve(*store, b, "b-err", budget1, {}, {});
  ASSERT_FALSE(r1.has_value());
  EXPECT_EQ(r1.error().kind, ErrorKind::kPermanent);
  EXPECT_EQ(r1.error().phase, "control_read");
  EXPECT_EQ(cache.size(), 0U);

  // Next caller becomes the leader immediately and succeeds instead of hanging on a stale mark.
  clock.expire_on_wait = true;
  auto budget2 = default_budget(clock);
  const auto r2 = cache.resolve(*store, b, "b-err", budget2, {}, {});
  ASSERT_TRUE(r2.has_value());
  EXPECT_EQ(r2->status, ResolutionStatus::kReady);
  EXPECT_EQ(cache.size(), 1U);
}

TEST(ControlCache, FollowerCancellationDoesNotDisturbLeader) {
  FakePools pools;
  WaitClock clock;
  Metrics metrics;
  ControlCache cache(clock, metrics);
  const BucketId b{.tenant = "t", .instance = "b-cancel"};

  test::Gate reading;
  test::Gate release;

  auto leader_store = pools.control();
  auto follower_store = pools.control();
  leader_store->faults.set_hook(FakeOp::Read,
                                [&](std::size_t, const FakeCall&) -> Result<FakeAction> {
                                  reading.open();
                                  release.wait("release leader");
                                  return FakeAction::Proceed;
                                });

  Result<Resolution> leader_res = Resolution::budget_exhausted();
  Result<Resolution> follower_res = Resolution::budget_exhausted();
  std::stop_source follower_stop;

  std::jthread leader([&] {
    auto budget = default_budget(clock, 5, 5s, 10ms, 100ms);
    leader_res = cache.resolve(*leader_store, b, "cancel-name", budget, {}, {});
  });

  reading.wait("leader read");

  std::jthread follower([&] {
    auto budget = default_budget(clock, 5, 5s, 10ms, 100ms);
    follower_res =
        cache.resolve(*follower_store, b, "cancel-name", budget, {}, follower_stop.get_token());
  });

  clock.waiting.wait_for(1, "cancellable follower wait");
  follower_stop.request_stop();
  follower.join();

  release.open();
  leader.join();
  ASSERT_FALSE(follower_res.has_value());
  EXPECT_EQ(follower_res.error().kind, ErrorKind::kCancelled);

  ASSERT_TRUE(leader_res.has_value());
  EXPECT_EQ(leader_res->status, ResolutionStatus::kReady);
  EXPECT_EQ(leader_res->control.bucket_name, "cancel-name");
}

}  // namespace
}  // namespace tiering::ingress
