// SPDX-License-Identifier: LGPL-2.1-or-later
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "scheduler_env.h"
#include "tiering/agent/config.h"
#include "tiering/agent/job.h"
#include "tiering/agent/metrics.h"
#include "tiering/agent/reaper.h"
#include "tiering/agent/scheduler.h"
#include "tiering/bounded_queue.h"
#include "tiering/error.h"
#include "tiering/fake_clock.h"
#include "tiering/fake_pools.h"
#include "tiering/store.h"

namespace tiering::agent {
namespace {

TEST(SchedulerScale, FiltersForeignShardsInTick) {
  FakePools pools;
  auto store = pools.schedule();
  auto* raw_store = store.get();
  for (int s = 0; s < 6; ++s) {
    insert_key(*store, "1..bucket.0." + std::to_string(s), "k" + std::to_string(s));
  }

  Config cfg;
  cfg.agent_shard_count = 3;
  cfg.agent_shard_index = 1;
  cfg.schedule_page_size = 10;
  FakeClock clock(unix_time(2 * 86400 + 100));
  Metrics metrics;
  JobQueue queue(100);
  InflightSet inflight;

  Scheduler scheduler({.config = cfg,
                       .day_seconds = 86400,
                       .clock = clock,
                       .store = std::move(store),
                       .queue = queue,
                       .inflight = inflight,
                       .metrics = &metrics});
  ASSERT_TRUE(scheduler.tick(1));
  ASSERT_EQ(queue.size(), 2U);
  const auto j1 = pop_job(queue);
  const auto j2 = pop_job(queue);
  EXPECT_EQ(j1.shard, 1U);
  EXPECT_EQ(j1.key, "k1");
  EXPECT_EQ(j2.shard, 4U);
  EXPECT_EQ(j2.key, "k4");
  EXPECT_EQ(metrics.schedule_oid_foreign.load(), 4U);
  EXPECT_EQ(raw_store->faults.calls(FakeOp::Page), 2U);

  Config all_cfg;
  all_cfg.agent_shard_count = 1;
  all_cfg.agent_shard_index = 0;
  all_cfg.schedule_page_size = 10;
  Metrics all_metrics;
  JobQueue all_queue(100);
  InflightSet all_inflight;
  Scheduler all_scheduler({.config = all_cfg,
                           .day_seconds = 86400,
                           .clock = clock,
                           .store = pools.schedule(),
                           .queue = all_queue,
                           .inflight = all_inflight,
                           .metrics = &all_metrics});
  ASSERT_TRUE(all_scheduler.tick(1));
  EXPECT_EQ(all_queue.size(), 6U);
}

TEST(SchedulerScale, FiltersForeignShardsInRunPassWithoutRemovingThem) {
  FakePools pools;
  auto store = pools.schedule();
  auto* raw_store = store.get();
  insert_key(*store, "1..b.0.0", "k0");
  insert_key(*store, "1..b.0.2", "k2");
  make_empty_oid(*store, "1..b.0.1");
  make_empty_oid(*store, "1..b.0.3");

  Config cfg;
  cfg.agent_shard_count = 2;
  cfg.agent_shard_index = 0;
  cfg.schedule_page_size = 10;
  FakeClock clock(unix_time(2 * 86400 + 100));
  Metrics metrics;
  JobQueue queue(100);
  InflightSet inflight;

  Scheduler scheduler({.config = cfg,
                       .day_seconds = 86400,
                       .clock = clock,
                       .store = std::move(store),
                       .queue = queue,
                       .inflight = inflight,
                       .metrics = &metrics});
  ASSERT_TRUE(scheduler.run_pass({.closed_day = 1}));
  ASSERT_EQ(queue.size(), 2U);
  EXPECT_EQ(pop_job(queue).key, "k0");
  EXPECT_EQ(pop_job(queue).key, "k2");
  EXPECT_EQ(raw_store->faults.calls(FakeOp::RemoveIfVersion), 0U);

  const auto names = pools.names(FakePool::Schedule);
  EXPECT_NE(std::find(names.begin(), names.end(), "1..b.0.1"), names.end());
  EXPECT_NE(std::find(names.begin(), names.end(), "1..b.0.3"), names.end());
}

TEST(SchedulerScale, EnqueuesEmptyObjectsToReaperAndDispatchesRemaining) {
  FakePools pools;
  auto store = pools.schedule();
  auto* raw_store = store.get();
  for (int i = 0; i < 100; ++i) {
    make_empty_oid(*store, "1..b" + std::to_string(i) + ".0.0");
  }
  insert_key(*store, "2..b.0.0", "k");

  Config cfg;
  cfg.schedule_page_size = 10;
  FakeClock clock(unix_time(3 * 86400 + 100));
  Metrics metrics;
  JobQueue queue(100);
  InflightSet inflight;
  std::vector<std::unique_ptr<ScheduleStore>> reap_stores;
  reap_stores.push_back(pools.schedule());
  Reaper reaper({.stores = std::move(reap_stores), .capacity = 200, .metrics = &metrics});

  Scheduler scheduler({.config = cfg,
                       .day_seconds = 86400,
                       .clock = clock,
                       .store = std::move(store),
                       .queue = queue,
                       .inflight = inflight,
                       .metrics = &metrics,
                       .reaper = &reaper});
  ASSERT_TRUE(scheduler.tick(2));
  ASSERT_EQ(queue.size(), 1U);
  EXPECT_EQ(pop_job(queue).key, "k");
  EXPECT_EQ(raw_store->faults.calls(FakeOp::RemoveIfVersion), 0U);
  EXPECT_EQ(reaper.pending_len(), 100U);
  EXPECT_EQ(metrics.schedule_due_oids.load(), 1);
}

TEST(SchedulerScale, KeepsOverflowingObjectsWhenReaperQueueIsFull) {
  FakePools pools;
  auto store = pools.schedule();
  for (int i = 0; i < 20; ++i) {
    make_empty_oid(*store, "1..b" + two_digits(i) + ".0.0");
  }

  Config cfg;
  cfg.schedule_page_size = 10;
  FakeClock clock(unix_time(3 * 86400 + 100));
  Metrics metrics;
  JobQueue queue(100);
  InflightSet inflight;
  BoundedQueue<std::string> done(32);
  std::vector<std::unique_ptr<ScheduleStore>> reap_stores;
  reap_stores.push_back(pools.schedule());
  Reaper reaper({
      .stores = std::move(reap_stores),
      .capacity = 10,
      .metrics = &metrics,
      .on_item_done = [&](std::string_view oid) { done.try_push(std::string(oid)); },
  });

  Scheduler scheduler({.config = cfg,
                       .day_seconds = 86400,
                       .clock = clock,
                       .store = std::move(store),
                       .queue = queue,
                       .inflight = inflight,
                       .metrics = &metrics,
                       .reaper = &reaper});
  ASSERT_TRUE(scheduler.tick(2));
  EXPECT_EQ(metrics.schedule_reap_queue_full.load(), 10U);
  EXPECT_EQ(metrics.schedule_due_oids.load(), 10);

  reaper.start();
  for (int i = 0; i < 10; ++i) {
    ASSERT_EQ(done.pop().status, PopStatus::kItem);
  }
  EXPECT_EQ(metrics.schedule_oid_removed.load(), 10U);

  ASSERT_TRUE(scheduler.tick(2));
  EXPECT_EQ(metrics.schedule_due_oids.load(), 0);
  for (int i = 0; i < 10; ++i) {
    ASSERT_EQ(done.pop().status, PopStatus::kItem);
  }
  reaper.stop();

  EXPECT_EQ(metrics.schedule_oid_removed.load(), 20U);
  EXPECT_EQ(reaper.pending_len(), 0U);
  EXPECT_TRUE(pools.names(FakePool::Schedule).empty());
}

TEST(SchedulerScale, RelistSkipsObjectsPendingInReaper) {
  FakePools pools;
  auto store = pools.schedule();
  auto* raw_store = store.get();
  for (int i = 0; i < 5; ++i) {
    make_empty_oid(*store, "1..empty" + std::to_string(i) + ".0.0");
  }
  insert_key(*store, "1..has_key.0.0", "k");

  Config cfg;
  cfg.close_grace_ms = 0;
  cfg.schedule_page_size = 10;
  FakeClock clock(unix_time(2 * 86400 + 100));
  Metrics metrics;
  JobQueue queue(100);
  InflightSet inflight;
  std::vector<std::unique_ptr<ScheduleStore>> reap_stores;
  reap_stores.push_back(pools.schedule());
  Reaper reaper({.stores = std::move(reap_stores), .capacity = 20, .metrics = &metrics});

  Scheduler scheduler({.config = cfg,
                       .day_seconds = 86400,
                       .clock = clock,
                       .store = std::move(store),
                       .queue = queue,
                       .inflight = inflight,
                       .metrics = &metrics,
                       .reaper = &reaper});
  ASSERT_TRUE(scheduler.tick(1));
  EXPECT_EQ(reaper.pending_len(), 5U);

  const std::size_t before = raw_store->faults.calls(FakeOp::Page);
  ASSERT_TRUE(scheduler.tick(2));
  EXPECT_EQ(raw_store->faults.calls(FakeOp::Page) - before, 1U);
}

TEST(SchedulerScale, InlineRemovalKeepsObjectOnVersionMismatch) {
  FakePools pools;
  auto store = pools.schedule();
  make_empty_oid(*store, "1..oid1.0.0");
  make_empty_oid(*store, "1..oid2.0.0");

  store->faults.set_hook(FakeOp::RemoveIfVersion,
                         [&](std::size_t, const FakeCall& call) -> Result<FakeAction> {
                           if (call.oid == "1..oid2.0.0") {
                             pools.set(FakePool::Schedule, "1..oid2.0.0", "injected_key", "1");
                           }
                           return FakeAction::Proceed;
                         });

  Config cfg;
  cfg.close_grace_ms = 0;
  cfg.schedule_page_size = 10;
  FakeClock clock(unix_time(2 * 86400 + 100));
  Metrics metrics;
  JobQueue queue(100);
  InflightSet inflight;

  Scheduler scheduler({.config = cfg,
                       .day_seconds = 86400,
                       .clock = clock,
                       .store = std::move(store),
                       .queue = queue,
                       .inflight = inflight,
                       .metrics = &metrics});
  ASSERT_TRUE(scheduler.tick(1));
  EXPECT_EQ(metrics.schedule_oid_removed.load(), 1U);
  EXPECT_EQ(metrics.schedule_reap_version_mismatch.load(), 1U);
  EXPECT_EQ(pools.get(FakePool::Schedule, "1..oid2.0.0", "injected_key"), "1");
  EXPECT_EQ(metrics.schedule_due_oids.load(), 1);
}

}  // namespace
}  // namespace tiering::agent
