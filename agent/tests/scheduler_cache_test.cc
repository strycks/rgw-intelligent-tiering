// SPDX-License-Identifier: LGPL-2.1-or-later
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <sstream>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "scheduler_env.h"
#include "tiering/agent/config.h"
#include "tiering/agent/job.h"
#include "tiering/agent/metrics.h"
#include "tiering/agent/scheduler.h"
#include "tiering/bounded_queue.h"
#include "tiering/error.h"
#include "tiering/fake_clock.h"
#include "tiering/fake_pools.h"

namespace tiering::agent {
namespace {

TEST(Scheduler, CachesDueListAcrossTicksWithSameClosedDay) {
  FakePools pools;
  auto store = pools.schedule();
  auto* raw_store = store.get();
  JobQueue queue(10);
  InflightSet inflight;
  Metrics metrics;
  FakeClock clock(unix_time(200));
  Config cfg;
  cfg.close_grace_ms = 10000;
  cfg.schedule_page_size = 10;

  ASSERT_EQ(closed_now(clock, cfg), 2);
  insert_key(*store, "1..b.0.0", "key1");
  insert_key(*store, "2..b.0.0", "key2");

  Scheduler scheduler({.config = cfg,
                       .day_seconds = 60,
                       .clock = clock,
                       .store = std::move(store),
                       .queue = queue,
                       .inflight = inflight,
                       .metrics = &metrics});

  ASSERT_TRUE(scheduler.tick(closed_now(clock, cfg)));
  EXPECT_EQ(metrics.jobs_pushed.load(), 2U);
  EXPECT_EQ(raw_store->faults.calls(FakeOp::List), 1U);
  ASSERT_EQ(queue.size(), 2U);

  auto j1 = queue.pop();
  auto j2 = queue.pop();
  ASSERT_TRUE(j1.item && j2.item);
  if (j1.item && j2.item) {
    EXPECT_EQ(j1.item->job().day, 1);
    EXPECT_EQ(j2.item->job().day, 2);
  }

  const std::size_t pages_before = raw_store->faults.calls(FakeOp::Page);
  ASSERT_TRUE(scheduler.tick(closed_now(clock, cfg)));
  EXPECT_EQ(raw_store->faults.calls(FakeOp::List), 1U);
  EXPECT_EQ(raw_store->faults.calls(FakeOp::Page) - pages_before, 2U);
  EXPECT_EQ(metrics.jobs_pushed.load(), 2U);
  EXPECT_EQ(queue.size(), 0U);
  EXPECT_EQ(metrics.passes.load(), 2U);
  EXPECT_EQ(metrics.schedule_oid_listings.load(), 1U);
}

TEST(Scheduler, DropsRemovedEmptyAndSkipsOpenObjectInCache) {
  FakePools pools;
  auto store = pools.schedule();
  auto* raw_store = store.get();
  JobQueue queue(10);
  InflightSet inflight;
  Metrics metrics;
  FakeClock clock(unix_time(200));
  Config cfg;
  cfg.close_grace_ms = 10000;
  cfg.schedule_page_size = 10;

  insert_key(*store, "1..b.0.0", "key1");
  make_empty_oid(*store, "2..b.0.0");
  insert_key(*store, "3..b.0.0", "key3");

  std::vector<std::string> read_oids;
  raw_store->faults.set_hook(FakeOp::Page,
                             [&](std::size_t, const FakeCall& call) -> Result<FakeAction> {
                               read_oids.emplace_back(call.oid);
                               return FakeAction::Proceed;
                             });

  Scheduler scheduler({.config = cfg,
                       .day_seconds = 60,
                       .clock = clock,
                       .store = std::move(store),
                       .queue = queue,
                       .inflight = inflight,
                       .metrics = &metrics});

  ASSERT_TRUE(scheduler.tick(closed_now(clock, cfg)));
  EXPECT_EQ(raw_store->faults.calls(FakeOp::RemoveIfVersion), 1U);
  for (const auto& oid : read_oids) {
    EXPECT_NE(oid, "3..b.0.0");
  }
  read_oids.clear();

  ASSERT_TRUE(scheduler.tick(closed_now(clock, cfg)));
  EXPECT_EQ(read_oids, std::vector<std::string>{"1..b.0.0"});
  EXPECT_EQ(metrics.schedule_due_oids.load(), 1);
}

TEST(Scheduler, RelistsWhenClosedDayAdvancesAfterLateWrite) {
  FakePools pools;
  auto store = pools.schedule();
  auto* raw_store = store.get();
  JobQueue queue(10);
  InflightSet inflight;
  Metrics metrics;
  FakeClock clock(unix_time(200));
  Config cfg;
  cfg.close_grace_ms = 10000;
  cfg.schedule_page_size = 10;

  make_empty_oid(*store, "1..b.0.0");

  Scheduler scheduler({.config = cfg,
                       .day_seconds = 60,
                       .clock = clock,
                       .store = std::move(store),
                       .queue = queue,
                       .inflight = inflight,
                       .metrics = &metrics});

  ASSERT_TRUE(scheduler.tick(closed_now(clock, cfg)));
  EXPECT_EQ(raw_store->faults.calls(FakeOp::RemoveIfVersion), 1U);

  pools.set(FakePool::Schedule, "1..b.0.0", "late_key1", "1");
  pools.set(FakePool::Schedule, "3..b.0.0", "key3", "1");

  ASSERT_TRUE(scheduler.tick(closed_now(clock, cfg)));
  EXPECT_EQ(queue.size(), 0U);
  EXPECT_EQ(raw_store->faults.calls(FakeOp::List), 1U);

  clock.advance(60s);
  ASSERT_EQ(closed_now(clock, cfg), 3);
  ASSERT_TRUE(scheduler.tick(closed_now(clock, cfg)));
  EXPECT_EQ(raw_store->faults.calls(FakeOp::List), 2U);
  ASSERT_EQ(queue.size(), 2U);

  const auto j1 = pop_job(queue);
  const auto j2 = pop_job(queue);
  EXPECT_EQ(j1.day, 1);
  EXPECT_EQ(j1.key, "late_key1");
  EXPECT_EQ(j2.day, 3);
  EXPECT_EQ(j2.key, "key3");
}

TEST(Scheduler, FailedListInvalidatesCacheAndRelistsNextTick) {
  FakePools pools;
  auto store = pools.schedule();
  auto* raw_store = store.get();
  insert_key(*store, "1..b.0.0", "key1");
  JobQueue queue(10);
  InflightSet inflight;
  Metrics metrics;
  std::ostringstream log_buf;
  Logger logger(log_buf);
  FakeClock clock(unix_time(200));
  Config cfg;
  cfg.close_grace_ms = 10000;
  cfg.schedule_page_size = 10;
  cfg.scheduler_relist_interval_ms = 10000;

  raw_store->faults.set_hook(FakeOp::List,
                             [](std::size_t n, const FakeCall&) -> Result<FakeAction> {
                               if (n == 2) {
                                 return fail(ErrorKind::kTransient, "list failure");
                               }
                               return FakeAction::Proceed;
                             });

  Scheduler scheduler({.config = cfg,
                       .day_seconds = 60,
                       .clock = clock,
                       .store = std::move(store),
                       .queue = queue,
                       .inflight = inflight,
                       .metrics = &metrics,
                       .logger = &logger});
  const auto closed = closed_now(clock, cfg);

  // Populate a valid cache first.
  ASSERT_TRUE(scheduler.tick(closed));
  ASSERT_TRUE(scheduler.due_valid());
  EXPECT_EQ(raw_store->faults.calls(FakeOp::List), 1U);
  EXPECT_EQ(queue.size(), 1U);
  EXPECT_EQ(pop_job(queue).key, "key1");

  // Expire relist interval and fail the second listing.
  clock.advance(10s);
  EXPECT_FALSE(scheduler.tick(closed));
  EXPECT_EQ(raw_store->faults.calls(FakeOp::List), 2U);
  EXPECT_EQ(metrics.list_error.load(), 1U);
  EXPECT_EQ(metrics.schedule_due_oids.load(), 0);
  EXPECT_FALSE(scheduler.due_valid());
  EXPECT_NE(log_buf.str().find(R"("op":"list_oids")"), std::string::npos);
  EXPECT_NE(log_buf.str().find(R"("level":"error")"), std::string::npos);

  // Retry without advancing the clock: cache must be invalid so a third listing runs.
  ASSERT_TRUE(scheduler.tick(closed));
  EXPECT_EQ(raw_store->faults.calls(FakeOp::List), 3U);
  EXPECT_EQ(queue.size(), 1U);
}

TEST(Scheduler, RelistsOnlyAfterConfiguredInterval) {
  // Interval = 10000ms.
  {
    FakePools pools;
    auto store = pools.schedule();
    auto* raw_store = store.get();
    insert_key(*store, "1..b.0.0", "k1");
    JobQueue queue(10);
    InflightSet inflight;
    FakeClock clock(unix_time(100));
    Config cfg;
    cfg.close_grace_ms = 10000;
    cfg.schedule_page_size = 10;
    cfg.scheduler_relist_interval_ms = 10000;

    Scheduler scheduler({.config = cfg,
                         .day_seconds = 60,
                         .clock = clock,
                         .store = std::move(store),
                         .queue = queue,
                         .inflight = inflight});
    ASSERT_TRUE(scheduler.tick(1));
    EXPECT_EQ(raw_store->faults.calls(FakeOp::List), 1U);

    clock.advance(5s);
    ASSERT_TRUE(scheduler.tick(1));
    EXPECT_EQ(raw_store->faults.calls(FakeOp::List), 1U);

    clock.advance(5s);
    ASSERT_TRUE(scheduler.tick(1));
    EXPECT_EQ(raw_store->faults.calls(FakeOp::List), 2U);
  }

  // Interval = 0: never relists while closed day stays the same.
  {
    FakePools pools;
    auto store = pools.schedule();
    auto* raw_store = store.get();
    insert_key(*store, "1..b.0.0", "k1");
    JobQueue queue(10);
    InflightSet inflight;
    FakeClock clock(unix_time(100));
    Config cfg;
    cfg.close_grace_ms = 10000;
    cfg.schedule_page_size = 10;
    cfg.scheduler_relist_interval_ms = 0;

    Scheduler scheduler({.config = cfg,
                         .day_seconds = 60,
                         .clock = clock,
                         .store = std::move(store),
                         .queue = queue,
                         .inflight = inflight});
    for (int i = 0; i < 60; ++i) {
      ASSERT_TRUE(scheduler.tick(1));
      clock.advance(60s);
    }
    EXPECT_EQ(raw_store->faults.calls(FakeOp::List), 1U);
  }
}

TEST(Scheduler, RepushesReleasedKeyFromCacheWithoutRelisting) {
  FakePools pools;
  auto store = pools.schedule();
  auto* raw_store = store.get();
  insert_key(*store, "1..b.0.0", "key1");
  insert_key(*store, "1..b.0.0", "key2");
  JobQueue queue(10);
  InflightSet inflight;
  Metrics metrics;
  FakeClock clock(unix_time(140));
  Config cfg;
  cfg.close_grace_ms = 10000;
  cfg.schedule_page_size = 10;

  Scheduler scheduler({.config = cfg,
                       .day_seconds = 60,
                       .clock = clock,
                       .store = std::move(store),
                       .queue = queue,
                       .inflight = inflight,
                       .metrics = &metrics});
  ASSERT_TRUE(scheduler.tick(closed_now(clock, cfg)));
  ASSERT_EQ(queue.size(), 2U);

  auto j1 = queue.pop();
  auto j2 = queue.pop();
  ASSERT_TRUE(j1.item && j2.item);
  // Release key1 while keeping key2 in flight.
  j1.item.reset();

  ASSERT_TRUE(scheduler.tick(closed_now(clock, cfg)));
  EXPECT_EQ(raw_store->faults.calls(FakeOp::List), 1U);
  ASSERT_EQ(queue.size(), 1U);
  EXPECT_EQ(pop_job(queue).key, "key1");
}

TEST(Scheduler, RunPassAlwaysListsAndDoesNotMutateCache) {
  FakePools pools;
  auto store = pools.schedule();
  auto* raw_store = store.get();
  insert_key(*store, "1..b.0.0", "key1");
  JobQueue queue(10);
  InflightSet inflight;
  Metrics metrics;
  FakeClock clock(unix_time(140));
  Config cfg;
  cfg.close_grace_ms = 10000;
  cfg.schedule_page_size = 10;

  Scheduler scheduler({.config = cfg,
                       .day_seconds = 60,
                       .clock = clock,
                       .store = std::move(store),
                       .queue = queue,
                       .inflight = inflight,
                       .metrics = &metrics});

  const auto closed = closed_now(clock, cfg);
  ASSERT_TRUE(scheduler.tick(closed));
  EXPECT_EQ(raw_store->faults.calls(FakeOp::List), 1U);
  EXPECT_EQ(metrics.schedule_oid_listings.load(), 1U);

  ASSERT_TRUE(scheduler.run_pass({.closed_day = closed}));
  EXPECT_EQ(raw_store->faults.calls(FakeOp::List), 2U);
  EXPECT_EQ(metrics.schedule_oid_listings.load(), 2U);

  ASSERT_TRUE(scheduler.tick(closed));
  EXPECT_EQ(raw_store->faults.calls(FakeOp::List), 2U);
  EXPECT_EQ(metrics.schedule_oid_listings.load(), 2U);
}

TEST(Scheduler, RunLoopsOnInjectedClockAndSkipsMissedTicks) {
  FakePools pools;
  auto store = pools.schedule();
  auto* raw_store = store.get();
  insert_key(*store, "1..b.0.0", "k1");
  insert_key(*store, "1..b.0.0", "k2");
  JobQueue queue(100);
  InflightSet inflight;
  Metrics metrics;
  CountingSleepClock clock(unix_time(200));
  Config cfg;
  cfg.close_grace_ms = 10000;
  cfg.schedule_page_size = 10;
  cfg.scheduler_tick_ms = 100;

  std::stop_source stop_source;
  int sleep_calls = 0;
  clock.on_sleep = [&](std::chrono::nanoseconds d, const std::stop_token& /*stop*/) {
    clock.sleeps.push_back(d);
    clock.clock.advance(d);
    ++sleep_calls;
    if (sleep_calls == 4) {
      stop_source.request_stop();
      return false;
    }
    return true;
  };

  // First tick runs slowly (350ms > 100ms), subsequent ticks are instant.
  raw_store->faults.set_hook(FakeOp::List,
                             [&](std::size_t n, const FakeCall&) -> Result<FakeAction> {
                               if (n == 1) {
                                 clock.clock.advance(350ms);
                               }
                               return FakeAction::Proceed;
                             });

  Scheduler scheduler({.config = cfg,
                       .day_seconds = 60,
                       .clock = clock,
                       .store = std::move(store),
                       .queue = queue,
                       .inflight = inflight,
                       .metrics = &metrics});
  const auto res = scheduler.run(stop_source.get_token());
  ASSERT_FALSE(res);
  EXPECT_EQ(res.error().kind, ErrorKind::kCancelled);
  EXPECT_EQ(raw_store->faults.calls(FakeOp::List), 1U);
  EXPECT_EQ(metrics.passes.load(), 4U);
  EXPECT_EQ(queue.size(), 2U);
  ASSERT_EQ(clock.sleeps.size(), 4U);
  // After the 350ms overrun, scheduler waits one full interval instead of firing missed ticks.
  EXPECT_EQ(clock.sleeps[0], 100ms);
  EXPECT_EQ(clock.sleeps[1], 100ms);
}

}  // namespace
}  // namespace tiering::agent
