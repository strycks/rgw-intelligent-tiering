// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/agent/scheduler.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <functional>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "scheduler_env.h"
#include "tiering/agent/closed_day.h"
#include "tiering/agent/config.h"
#include "tiering/agent/job.h"
#include "tiering/agent/metrics.h"
#include "tiering/agent/reaper.h"
#include "tiering/error.h"
#include "tiering/fake_clock.h"
#include "tiering/fake_pools.h"
#include "tiering/store.h"

namespace tiering::agent {
namespace {

TEST(Scheduler, ClosedDayMatchesGoVectors) {
  const auto day = closed_day(185, 15000, 60);
  ASSERT_TRUE(day);
  EXPECT_EQ(*day, 1);
  EXPECT_FALSE(closed_day(5, 10000, 60));
}

TEST(Scheduler, PushesDueDaysInOrderAndSuppressesInflightDuplicates) {
  FakePools pools;
  auto store = pools.schedule();
  JobQueue queue(10);
  InflightSet inflight;
  Metrics metrics;
  FakeClock clock(unix_time(200));
  Config cfg;
  cfg.close_grace_ms = 10000;
  cfg.schedule_page_size = 10;

  insert_key(*store, "1..b.0.0", "k1");
  insert_key(*store, "2..b.0.0", "k1");
  insert_key(*store, "2..b.0.0", "k2");
  insert_key(*store, "3..b.0.0", "k3");

  Scheduler scheduler({.config = cfg,
                       .day_seconds = 60,
                       .clock = clock,
                       .store = std::move(store),
                       .queue = queue,
                       .inflight = inflight,
                       .metrics = &metrics});
  ASSERT_TRUE(scheduler.run_pass({.closed_day = 2}));

  ASSERT_EQ(queue.size(), 2U);
  const auto j1 = pop_job(queue);
  EXPECT_EQ(j1.day, 1);
  EXPECT_EQ(j1.key, "k1");

  const auto j2 = pop_job(queue);
  EXPECT_EQ(j2.day, 2);
  EXPECT_EQ(j2.key, "k2");
}

TEST(Scheduler, RemovesOnlyClosedEmptyObjects) {
  FakePools pools;
  auto store = pools.schedule();
  JobQueue queue(10);
  InflightSet inflight;
  Metrics metrics;
  FakeClock clock(unix_time(200));
  Config cfg;
  cfg.close_grace_ms = 10000;
  cfg.schedule_page_size = 10;

  make_empty_oid(*store, "1..b.0.0");
  make_empty_oid(*store, "3..b.0.0");

  Scheduler scheduler({.config = cfg,
                       .day_seconds = 60,
                       .clock = clock,
                       .store = std::move(store),
                       .queue = queue,
                       .inflight = inflight,
                       .metrics = &metrics});
  ASSERT_TRUE(scheduler.run_pass({.closed_day = 2, .include_open_day = true}));

  EXPECT_EQ(pools.names(FakePool::Schedule), std::vector<std::string>{"3..b.0.0"});
}

TEST(Scheduler, DoesNotRemoveEmptyOpenObjectWhenIncluded) {
  FakePools pools;
  auto store = pools.schedule();
  JobQueue queue(10);
  InflightSet inflight;
  Metrics metrics;
  FakeClock clock(unix_time(200));
  Config cfg;
  cfg.close_grace_ms = 10000;
  cfg.schedule_page_size = 10;

  make_empty_oid(*store, "3..b.0.0");

  Scheduler scheduler({.config = cfg,
                       .day_seconds = 60,
                       .clock = clock,
                       .store = std::move(store),
                       .queue = queue,
                       .inflight = inflight,
                       .metrics = &metrics});
  ASSERT_TRUE(scheduler.run_pass({.closed_day = 2, .include_open_day = true}));

  EXPECT_EQ(pools.names(FakePool::Schedule), std::vector<std::string>{"3..b.0.0"});
}

TEST(Scheduler, PaginatesKeysAndStopsOnEmptyFollowUpClaimingMore) {
  FakePools pools;
  auto store = pools.schedule();
  JobQueue queue(10);
  InflightSet inflight;
  Metrics metrics;
  FakeClock clock(unix_time(200));
  Config cfg;
  cfg.close_grace_ms = 10000;
  cfg.schedule_page_size = 2;

  for (int i = 1; i <= 5; ++i) {
    insert_key(*store, "1..b.0.0", "key-" + std::to_string(i));
  }

  Scheduler scheduler({.config = cfg,
                       .day_seconds = 60,
                       .clock = clock,
                       .store = std::move(store),
                       .queue = queue,
                       .inflight = inflight,
                       .metrics = &metrics});
  ASSERT_TRUE(scheduler.run_pass({.closed_day = 2}));
  ASSERT_EQ(queue.size(), 5U);
  for (int i = 1; i <= 5; ++i) {
    EXPECT_EQ(pop_job(queue).key, "key-" + std::to_string(i));
  }

  auto empty_more = std::make_unique<StubScheduleStore>();
  int pages = 0;
  empty_more->on_page = [&](std::string_view, std::string_view start_after,
                            std::size_t) -> Result<VersionedKeyPage> {
    ++pages;
    if (start_after.empty()) {
      return VersionedKeyPage{.keys = {"a"}, .more = true, .version = 1};
    }
    return VersionedKeyPage{.keys = {}, .more = true, .version = 1};
  };

  JobQueue queue2(10);
  InflightSet inflight2;
  Scheduler scheduler2({.config = cfg,
                        .day_seconds = 60,
                        .clock = clock,
                        .store = std::move(empty_more),
                        .queue = queue2,
                        .inflight = inflight2});
  ASSERT_TRUE(scheduler2.run_pass({.closed_day = 2}));
  EXPECT_EQ(pages, 2);
  EXPECT_EQ(queue2.size(), 1U);
}

TEST(Scheduler, TreatsVersionZeroEmptyObjectAsRemoved) {
  Config cfg;
  cfg.close_grace_ms = 10000;
  cfg.schedule_page_size = 10;
  FakeClock clock(unix_time(200));

  // Inline path.
  {
    auto stub = std::make_unique<StubScheduleStore>();
    auto* raw = stub.get();
    stub->on_page = [](std::string_view, std::string_view,
                       std::size_t) -> Result<VersionedKeyPage> {
      return VersionedKeyPage{.keys = {}, .more = false, .version = 0};
    };
    JobQueue queue(10);
    InflightSet inflight;
    Metrics metrics;
    std::ostringstream log_buf;
    Logger logger(log_buf);
    Scheduler scheduler({.config = cfg,
                         .day_seconds = 60,
                         .clock = clock,
                         .store = std::move(stub),
                         .queue = queue,
                         .inflight = inflight,
                         .metrics = &metrics,
                         .logger = &logger});
    ASSERT_TRUE(scheduler.tick(2));
    EXPECT_EQ(raw->remove_if_version_calls, 0);
    EXPECT_EQ(metrics.schedule_oid_removed.load(), 1U);
    EXPECT_EQ(metrics.schedule_due_oids.load(), 0);
    EXPECT_EQ(scheduler.due_count(), 0U);
    EXPECT_TRUE(log_buf.str().empty());
  }

  // Reaper path.
  {
    auto stub = std::make_unique<StubScheduleStore>();
    stub->on_page = [](std::string_view, std::string_view,
                       std::size_t) -> Result<VersionedKeyPage> {
      return VersionedKeyPage{.keys = {}, .more = false, .version = 0};
    };
    FakePools pools;
    std::vector<std::unique_ptr<ScheduleStore>> reap_stores;
    reap_stores.push_back(pools.schedule());
    Metrics metrics;
    Reaper reaper({.stores = std::move(reap_stores), .capacity = 4, .metrics = &metrics});
    JobQueue queue(10);
    InflightSet inflight;
    Scheduler scheduler({.config = cfg,
                         .day_seconds = 60,
                         .clock = clock,
                         .store = std::move(stub),
                         .queue = queue,
                         .inflight = inflight,
                         .metrics = &metrics,
                         .reaper = &reaper});
    ASSERT_TRUE(scheduler.tick(2));
    EXPECT_EQ(reaper.pending_len(), 0U);
    EXPECT_EQ(metrics.schedule_oid_removed.load(), 1U);
    EXPECT_EQ(metrics.schedule_reap_errors.load(), 0U);
    EXPECT_EQ(metrics.schedule_due_oids.load(), 0);
  }
}

TEST(Scheduler, LogsInlineRemoveErrorWithoutCountingRemoved) {
  FakePools pools;
  auto store = pools.schedule();
  auto* raw_store = store.get();
  JobQueue queue(10);
  InflightSet inflight;
  Metrics metrics;
  std::ostringstream log_buf;
  Logger logger(log_buf);
  FakeClock clock(unix_time(200));
  Config cfg;
  cfg.close_grace_ms = 10000;
  cfg.schedule_page_size = 10;

  make_empty_oid(*store, "1..b.0.0");
  raw_store->faults.set_hook(FakeOp::RemoveIfVersion,
                             [](std::size_t, const FakeCall&) -> Result<FakeAction> {
                               return fail(ErrorKind::kTransient, "simulated remove error");
                             });

  Scheduler scheduler({.config = cfg,
                       .day_seconds = 60,
                       .clock = clock,
                       .store = std::move(store),
                       .queue = queue,
                       .inflight = inflight,
                       .metrics = &metrics,
                       .logger = &logger});
  ASSERT_TRUE(scheduler.run_pass({.closed_day = 2}));

  EXPECT_EQ(metrics.schedule_oid_removed.load(), 0U);
  const std::string out = log_buf.str();
  EXPECT_NE(out.find(R"("event":"diag")"), std::string::npos);
  EXPECT_NE(out.find(R"("op":"remove_oid")"), std::string::npos);
  EXPECT_NE(out.find(R"("level":"warn")"), std::string::npos);
}

TEST(Scheduler, ListErrorIncrementsMetricLogsAndReturnsError) {
  FakePools pools;
  auto store = pools.schedule();
  store->faults.set_hook(FakeOp::List, [](std::size_t, const FakeCall&) -> Result<FakeAction> {
    return fail(ErrorKind::kTransient, "simulated list error");
  });
  JobQueue queue(10);
  InflightSet inflight;
  Metrics metrics;
  std::ostringstream log_buf;
  Logger logger(log_buf);
  FakeClock clock(unix_time(200));
  Config cfg;
  cfg.close_grace_ms = 10000;
  cfg.schedule_page_size = 10;

  Scheduler scheduler({.config = cfg,
                       .day_seconds = 60,
                       .clock = clock,
                       .store = std::move(store),
                       .queue = queue,
                       .inflight = inflight,
                       .metrics = &metrics,
                       .logger = &logger});
  EXPECT_FALSE(scheduler.run_pass({.closed_day = 2}));
  EXPECT_EQ(metrics.list_error.load(), 1U);
  const std::string out = log_buf.str();
  EXPECT_NE(out.find(R"("event":"diag")"), std::string::npos);
  EXPECT_NE(out.find(R"("op":"list_oids")"), std::string::npos);
  EXPECT_NE(out.find(R"("level":"error")"), std::string::npos);
}

TEST(Scheduler, CountsAndSkipsUnparsableNames) {
  FakePools pools;
  auto store = pools.schedule();
  JobQueue queue(10);
  InflightSet inflight;
  Metrics metrics;
  FakeClock clock(unix_time(200));
  Config cfg;
  cfg.close_grace_ms = 10000;
  cfg.schedule_page_size = 10;

  insert_key(*store, "bad-name", "ignored");
  insert_key(*store, "1..b.0.0", "ok");

  Scheduler scheduler({.config = cfg,
                       .day_seconds = 60,
                       .clock = clock,
                       .store = std::move(store),
                       .queue = queue,
                       .inflight = inflight,
                       .metrics = &metrics});
  ASSERT_TRUE(scheduler.tick(2));
  EXPECT_EQ(metrics.oid_unparsed.load(), 1U);
  EXPECT_EQ(queue.size(), 1U);
}

}  // namespace
}  // namespace tiering::agent
