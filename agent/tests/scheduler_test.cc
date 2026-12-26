// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/agent/scheduler.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <latch>
#include <memory>
#include <mutex>
#include <span>
#include <sstream>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "tiering/agent/closed_day.h"
#include "tiering/agent/config.h"
#include "tiering/agent/dispatch.h"
#include "tiering/agent/job.h"
#include "tiering/agent/metrics.h"
#include "tiering/agent/reaper.h"
#include "tiering/bounded_queue.h"
#include "tiering/clock.h"
#include "tiering/error.h"
#include "tiering/fake_clock.h"
#include "tiering/fake_pools.h"
#include "tiering/store.h"

namespace tiering::agent {
namespace {

using namespace std::chrono_literals;

WallTime unix_time(std::int64_t seconds) { return WallTime{std::chrono::seconds(seconds)}; }

void insert_key(ScheduleStore& store, std::string_view oid, std::string_view key) {
  const std::string k(key);
  ASSERT_TRUE(store.insert(oid, {&k, 1}));
}

void make_empty_oid(ScheduleStore& store, std::string_view oid) {
  const std::string k = "temp";
  ASSERT_TRUE(store.insert(oid, {&k, 1}));
  ASSERT_TRUE(store.remove_key(oid, k));
}

Job pop_job(JobQueue& queue) {
  auto result = queue.pop();
  if (!result.item) {
    ADD_FAILURE() << "expected queued job";
    return {};
  }
  return result.item->job();
}

std::int64_t closed_now(const Clock& clock, const Config& cfg, std::int64_t ds = 60) {
  const auto sec = std::chrono::floor<std::chrono::seconds>(clock.now().time_since_epoch()).count();
  const auto day = closed_day(sec, cfg.close_grace_ms, ds);
  EXPECT_TRUE(day);
  return day.value_or(0);
}

struct CountingSleepClock final : Clock {
  explicit CountingSleepClock(WallTime start) : clock(start) {}
  FakeClock clock;
  mutable std::mutex mutex;
  std::chrono::nanoseconds total_sleep = 0ns;
  std::vector<std::chrono::nanoseconds> sleeps;
  std::function<bool(std::chrono::nanoseconds, const std::stop_token&)> on_sleep{};

  WallTime now() const override { return clock.now(); }
  SteadyTime steady_now() const override { return clock.steady_now(); }
  bool sleep_for(std::chrono::nanoseconds duration, std::stop_token stop) override {
    if (on_sleep) {
      return on_sleep(duration, stop);
    }
    if (stop.stop_requested()) {
      return false;
    }
    {
      const std::scoped_lock lock(mutex);
      total_sleep += duration;
      sleeps.push_back(duration);
    }
    clock.advance(duration);
    return true;
  }
  bool wait_until(std::unique_lock<std::mutex>& lock, std::condition_variable_any& changed,
                  SteadyTime deadline, std::stop_token stop,
                  const std::function<bool()>& ready) override {
    return clock.wait_until(lock, changed, deadline, stop, ready);
  }
};

struct BlockingSleepClock final : Clock {
  explicit BlockingSleepClock(WallTime start) : clock(start) {}
  FakeClock clock;
  std::latch entered{1};
  std::mutex mutex;
  std::condition_variable_any cv;

  WallTime now() const override { return clock.now(); }
  SteadyTime steady_now() const override { return clock.steady_now(); }
  bool sleep_for(std::chrono::nanoseconds /*duration*/, std::stop_token stop) override {
    entered.count_down();
    std::unique_lock lock(mutex);
    cv.wait(lock, stop, [] { return false; });
    return false;
  }
  bool wait_until(std::unique_lock<std::mutex>& lock, std::condition_variable_any& changed,
                  SteadyTime deadline, std::stop_token stop,
                  const std::function<bool()>& ready) override {
    return clock.wait_until(lock, changed, deadline, stop, ready);
  }
};

struct StubScheduleStore final : ScheduleStore {
  std::function<Result<void>(const ObjectVisitor&, const std::stop_token&)> on_list{};
  std::function<Result<VersionedKeyPage>(std::string_view, std::string_view, std::size_t)>
      on_page{};
  int remove_if_version_calls = 0;

  Result<void> list_objects(const ObjectVisitor& visit, std::stop_token stop) override {
    if (on_list) {
      return on_list(visit, stop);
    }
    return visit("1..b.0.0");
  }
  Result<VersionedKeyPage> read_page(std::string_view oid, std::string_view start_after,
                                     std::size_t max) override {
    return on_page(oid, start_after, max);
  }
  Result<bool> has_key(std::string_view, std::string_view) override { return false; }
  Result<void> insert(std::string_view, std::span<const std::string>) override { return {}; }
  Result<void> remove_key(std::string_view, std::string_view) override { return {}; }
  Result<void> remove_object(std::string_view) override { return {}; }
  Result<void> remove_object_if_version(std::string_view, std::uint64_t) override {
    ++remove_if_version_calls;
    return {};
  }
};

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

TEST(Scheduler, StopDuringListObjectsTransientErrorSkipsMetricAndDiag) {
  auto stub = std::make_unique<StubScheduleStore>();
  std::stop_source stop_source;
  stub->on_list = [&](const ObjectVisitor&, const std::stop_token&) -> Result<void> {
    stop_source.request_stop();
    return fail(ErrorKind::kTransient, "list failed during stop");
  };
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
                       .store = std::move(stub),
                       .queue = queue,
                       .inflight = inflight,
                       .metrics = &metrics,
                       .logger = &logger});
  const auto res = scheduler.tick(2, stop_source.get_token());
  ASSERT_FALSE(res);
  EXPECT_EQ(res.error().kind, ErrorKind::kCancelled);
  EXPECT_EQ(metrics.list_error.load(), 0U);
  EXPECT_FALSE(scheduler.due_valid());
  EXPECT_TRUE(log_buf.str().empty());
}

TEST(Scheduler, StopInsideReadSkipsRemovalAndErrorLogging) {
  Config cfg;
  cfg.close_grace_ms = 10000;
  cfg.schedule_page_size = 1;
  FakeClock clock(unix_time(200));

  // Empty versioned first page with stop requested inside read_page.
  {
    auto stub = std::make_unique<StubScheduleStore>();
    auto* raw = stub.get();
    std::stop_source stop_source;
    stub->on_page = [&](std::string_view, std::string_view,
                        std::size_t) -> Result<VersionedKeyPage> {
      stop_source.request_stop();
      return VersionedKeyPage{.keys = {}, .more = false, .version = 7};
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
    const auto res = scheduler.tick(2, stop_source.get_token());
    ASSERT_FALSE(res);
    EXPECT_EQ(res.error().kind, ErrorKind::kCancelled);
    EXPECT_EQ(raw->remove_if_version_calls, 0);
    EXPECT_EQ(metrics.schedule_oid_removed.load(), 0U);
    EXPECT_EQ(metrics.list_error.load(), 0U);
    EXPECT_EQ(scheduler.due_count(), 1U);
    EXPECT_TRUE(log_buf.str().empty());
  }

  // Transient error on first page with stop requested inside read_page.
  {
    auto stub = std::make_unique<StubScheduleStore>();
    std::stop_source stop_source;
    stub->on_page = [&](std::string_view, std::string_view,
                        std::size_t) -> Result<VersionedKeyPage> {
      stop_source.request_stop();
      return fail(ErrorKind::kTransient, "transient during stop");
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
    const auto res = scheduler.tick(2, stop_source.get_token());
    ASSERT_FALSE(res);
    EXPECT_EQ(res.error().kind, ErrorKind::kCancelled);
    EXPECT_EQ(metrics.list_error.load(), 0U);
    EXPECT_EQ(scheduler.due_count(), 1U);
    EXPECT_TRUE(log_buf.str().empty());
  }

  // Transient error on follow-up page with stop requested inside read_page.
  {
    auto stub = std::make_unique<StubScheduleStore>();
    std::stop_source stop_source;
    stub->on_page = [&](std::string_view, std::string_view after,
                        std::size_t) -> Result<VersionedKeyPage> {
      if (after.empty()) {
        return VersionedKeyPage{.keys = {"a"}, .more = true, .version = 1};
      }
      stop_source.request_stop();
      return fail(ErrorKind::kTransient, "follow-up transient during stop");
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
    const auto res = scheduler.tick(2, stop_source.get_token());
    ASSERT_FALSE(res);
    EXPECT_EQ(res.error().kind, ErrorKind::kCancelled);
    EXPECT_EQ(metrics.list_error.load(), 0U);
    EXPECT_EQ(scheduler.due_count(), 1U);
    EXPECT_TRUE(log_buf.str().empty());
  }
}

TEST(Scheduler, BlocksOnFullQueueAndReleasesReservationOnStop) {
  FakePools pools;
  auto store = pools.schedule();
  JobQueue queue(1);
  InflightSet inflight;
  Metrics metrics;
  BlockingSleepClock clock(unix_time(200));
  Config cfg;
  cfg.close_grace_ms = 10000;
  cfg.schedule_page_size = 10;
  cfg.scheduler_tick_ms = 100;

  insert_key(*store, "1..b.0.0", "k1");
  insert_key(*store, "1..b.0.0", "k2");

  std::stop_source stop_source;
  Scheduler scheduler({.config = cfg,
                       .day_seconds = 60,
                       .clock = clock,
                       .store = std::move(store),
                       .queue = queue,
                       .inflight = inflight,
                       .metrics = &metrics});

  std::jthread runner([&] {
    const auto res = scheduler.run(stop_source.get_token());
    EXPECT_FALSE(res);
    EXPECT_EQ(res.error().kind, ErrorKind::kCancelled);
  });

  // Wait until k1 fills the queue and k2 is reserved waiting to push.
  while (queue.size() < 1 || inflight.size() < 2) {
    std::this_thread::yield();
  }

  EXPECT_EQ(pop_job(queue).key, "k1");
  EXPECT_EQ(pop_job(queue).key, "k2");

  // Wait until the loop finishes the first tick and waits for the next tick interval.
  clock.entered.wait();
  stop_source.request_stop();
  runner.join();

  EXPECT_EQ(inflight.size(), 0U);
  EXPECT_EQ(metrics.passes.load(), 1U);
}

TEST(Scheduler, StopWhileQueueIsFullKeepsUnprocessedAndReleasesReservation) {
  FakePools pools;
  auto store = pools.schedule();
  auto* raw_store = store.get();
  JobQueue queue(1);
  InflightSet inflight;
  Metrics metrics;
  std::ostringstream log_buf;
  Logger logger(log_buf);
  FakeClock clock(unix_time(200));
  Config cfg;
  cfg.close_grace_ms = 10000;
  cfg.schedule_page_size = 10;

  insert_key(*store, "1..b.0.0", "k1");
  insert_key(*store, "1..b.0.0", "k2");
  insert_key(*store, "2..b.0.0", "k3");

  std::vector<std::string> read_oids;
  std::mutex read_mutex;
  raw_store->faults.set_hook(FakeOp::Page,
                             [&](std::size_t, const FakeCall& call) -> Result<FakeAction> {
                               const std::scoped_lock lock(read_mutex);
                               read_oids.emplace_back(call.oid);
                               return FakeAction::Proceed;
                             });

  std::stop_source stop_source;
  Scheduler scheduler({.config = cfg,
                       .day_seconds = 60,
                       .clock = clock,
                       .store = std::move(store),
                       .queue = queue,
                       .inflight = inflight,
                       .metrics = &metrics,
                       .logger = &logger});

  std::atomic<bool> finished = false;
  std::jthread runner([&] {
    const auto res = scheduler.tick(2, stop_source.get_token());
    EXPECT_FALSE(res);
    EXPECT_EQ(res.error().kind, ErrorKind::kCancelled);
    finished.store(true);
  });

  // k1 fills the queue; wait until inflight holds both k1 (queued) and k2 (blocked on push).
  while (inflight.size() < 2) {
    std::this_thread::yield();
  }
  stop_source.request_stop();
  runner.join();

  EXPECT_TRUE(finished.load());
  EXPECT_EQ(queue.size(), 1U);
  EXPECT_EQ(inflight.size(), 1U);
  EXPECT_EQ(scheduler.due_count(), 2U);
  EXPECT_EQ(metrics.list_error.load(), 0U);
  EXPECT_TRUE(log_buf.str().empty());

  EXPECT_EQ(pop_job(queue).key, "k1");
  EXPECT_EQ(inflight.size(), 0U);

  // Resume with a fresh stop token and verify both objects stay cached without relisting.
  {
    const std::scoped_lock lock(read_mutex);
    read_oids.clear();
  }
  Result<void> resumed_result;
  std::jthread resumer([&] { resumed_result = scheduler.tick(2); });
  EXPECT_EQ(pop_job(queue).key, "k1");
  EXPECT_EQ(pop_job(queue).key, "k2");
  EXPECT_EQ(pop_job(queue).key, "k3");
  resumer.join();
  ASSERT_TRUE(resumed_result);
  EXPECT_EQ(raw_store->faults.calls(FakeOp::List), 1U);
  const std::vector<std::string> expected_oids = {"1..b.0.0", "2..b.0.0"};
  EXPECT_EQ(read_oids, expected_oids);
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

TEST(Scheduler, RetriesFailedRemoveAndReadAndHandlesCancellation) {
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
  insert_key(*store, "2..b.0.0", "data_key");

  raw_store->faults.set_hook(FakeOp::RemoveIfVersion,
                             [](std::size_t, const FakeCall&) -> Result<FakeAction> {
                               return fail(ErrorKind::kTransient, "remove error");
                             });
  auto page_hook = [](std::size_t, const FakeCall& call) -> Result<FakeAction> {
    if (call.oid == "2..b.0.0") {
      return fail(ErrorKind::kTransient, "read error");
    }
    return FakeAction::Proceed;
  };
  raw_store->faults.set_hook(FakeOp::Page, page_hook);

  Scheduler scheduler({.config = cfg,
                       .day_seconds = 60,
                       .clock = clock,
                       .store = std::move(store),
                       .queue = queue,
                       .inflight = inflight,
                       .metrics = &metrics});

  ASSERT_TRUE(scheduler.tick(closed_now(clock, cfg)));
  EXPECT_EQ(metrics.schedule_oid_removed.load(), 0U);
  EXPECT_EQ(queue.size(), 0U);

  raw_store->faults.set_hook(FakeOp::RemoveIfVersion, {});
  raw_store->faults.set_hook(FakeOp::Page, {});
  ASSERT_TRUE(scheduler.tick(closed_now(clock, cfg)));
  EXPECT_EQ(metrics.schedule_oid_removed.load(), 1U);
  EXPECT_EQ(queue.size(), 1U);
  EXPECT_EQ(metrics.schedule_due_oids.load(), 1);
}

TEST(Scheduler, CancelInReadPageAndRemovePreservesDueListWithoutErrorMetric) {
  Config cfg;
  cfg.close_grace_ms = 10000;
  cfg.schedule_page_size = 10;

  // Cancel in read_page during tick with an unprocessed suffix.
  {
    FakePools pools;
    auto store = pools.schedule();
    auto* raw_store = store.get();
    insert_key(*store, "1..b1.0.0", "k1");
    insert_key(*store, "1..b2.0.0", "k2");
    JobQueue queue(10);
    InflightSet inflight;
    Metrics metrics;
    FakeClock clock(unix_time(200));
    std::stop_source stop_source;
    raw_store->faults.set_hook(FakeOp::Page,
                               [&](std::size_t, const FakeCall&) -> Result<FakeAction> {
                                 stop_source.request_stop();
                                 return fail(ErrorKind::kCancelled, "stopped");
                               });

    Scheduler scheduler({.config = cfg,
                         .day_seconds = 60,
                         .clock = clock,
                         .store = std::move(store),
                         .queue = queue,
                         .inflight = inflight,
                         .metrics = &metrics});
    const auto closed = closed_now(clock, cfg);
    const auto res = scheduler.tick(closed, stop_source.get_token());
    ASSERT_FALSE(res);
    EXPECT_EQ(res.error().kind, ErrorKind::kCancelled);
    EXPECT_EQ(metrics.list_error.load(), 0U);
    EXPECT_EQ(raw_store->faults.calls(FakeOp::Page), 1U);
    EXPECT_EQ(raw_store->faults.calls(FakeOp::RemoveIfVersion), 0U);
    EXPECT_EQ(raw_store->faults.calls(FakeOp::List), 1U);
    EXPECT_EQ(queue.size(), 0U);
    EXPECT_EQ(scheduler.due_count(), 2U);

    // Resume with a fresh stop token and verify exact retained OIDs without relisting.
    std::vector<std::string> resumed_oids;
    raw_store->faults.set_hook(FakeOp::Page,
                               [&](std::size_t, const FakeCall& call) -> Result<FakeAction> {
                                 resumed_oids.emplace_back(call.oid);
                                 return FakeAction::Proceed;
                               });
    ASSERT_TRUE(scheduler.tick(closed));
    EXPECT_EQ(raw_store->faults.calls(FakeOp::List), 1U);
    const std::vector<std::string> expected_oids = {"1..b1.0.0", "1..b2.0.0"};
    EXPECT_EQ(resumed_oids, expected_oids);
  }

  // Cancel in remove_object_if_version during tick.
  {
    FakePools pools;
    auto store = pools.schedule();
    auto* raw_store = store.get();
    make_empty_oid(*store, "1..b.0.0");
    JobQueue queue(10);
    InflightSet inflight;
    Metrics metrics;
    FakeClock clock(unix_time(200));
    std::stop_source stop_source;
    raw_store->faults.set_hook(FakeOp::RemoveIfVersion,
                               [&](std::size_t, const FakeCall&) -> Result<FakeAction> {
                                 stop_source.request_stop();
                                 return fail(ErrorKind::kCancelled, "stopped");
                               });

    Scheduler scheduler({.config = cfg,
                         .day_seconds = 60,
                         .clock = clock,
                         .store = std::move(store),
                         .queue = queue,
                         .inflight = inflight,
                         .metrics = &metrics});
    const auto closed = closed_now(clock, cfg);
    const auto res = scheduler.tick(closed, stop_source.get_token());
    ASSERT_FALSE(res);
    EXPECT_EQ(res.error().kind, ErrorKind::kCancelled);
    EXPECT_EQ(raw_store->faults.calls(FakeOp::RemoveIfVersion), 1U);
    EXPECT_EQ(metrics.schedule_oid_removed.load(), 0U);
    EXPECT_EQ(metrics.list_error.load(), 0U);
    EXPECT_EQ(scheduler.due_count(), 1U);

    // Resume and verify the exact OID is re-read and removed without relisting.
    std::vector<std::string> resumed_oids;
    raw_store->faults.set_hook(FakeOp::RemoveIfVersion, {});
    raw_store->faults.set_hook(FakeOp::Page,
                               [&](std::size_t, const FakeCall& call) -> Result<FakeAction> {
                                 resumed_oids.emplace_back(call.oid);
                                 return FakeAction::Proceed;
                               });
    ASSERT_TRUE(scheduler.tick(closed));
    EXPECT_EQ(raw_store->faults.calls(FakeOp::List), 1U);
    EXPECT_EQ(resumed_oids, std::vector<std::string>{"1..b.0.0"});
    EXPECT_EQ(metrics.schedule_oid_removed.load(), 1U);
    EXPECT_EQ(scheduler.due_count(), 0U);
  }

  // Cancel in read_page during run_pass.
  {
    FakePools pools;
    auto store = pools.schedule();
    auto* raw_store = store.get();
    insert_key(*store, "1..b.0.0", "k1");
    JobQueue queue(10);
    InflightSet inflight;
    Metrics metrics;
    FakeClock clock(unix_time(200));
    std::stop_source stop_source;
    raw_store->faults.set_hook(FakeOp::Page,
                               [&](std::size_t, const FakeCall&) -> Result<FakeAction> {
                                 stop_source.request_stop();
                                 return fail(ErrorKind::kCancelled, "stopped");
                               });

    Scheduler scheduler({.config = cfg,
                         .day_seconds = 60,
                         .clock = clock,
                         .store = std::move(store),
                         .queue = queue,
                         .inflight = inflight,
                         .metrics = &metrics});
    const auto res =
        scheduler.run_pass({.closed_day = closed_now(clock, cfg)}, stop_source.get_token());
    ASSERT_FALSE(res);
    EXPECT_EQ(res.error().kind, ErrorKind::kCancelled);
    EXPECT_EQ(metrics.list_error.load(), 0U);
    EXPECT_EQ(raw_store->faults.calls(FakeOp::Page), 1U);
    EXPECT_FALSE(scheduler.due_valid());
  }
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

TEST(Scheduler, HoldoffSkipsBlockedKeyUntilExpiry) {
  FakePools pools;
  auto store = pools.schedule();
  insert_key(*store, "1..b.0.0", "keyA");
  insert_key(*store, "1..b.0.0", "keyB");
  JobQueue queue(10);
  InflightSet inflight;
  Metrics metrics;
  FakeClock clock(unix_time(200));
  Config cfg;
  cfg.close_grace_ms = 10000;
  cfg.schedule_page_size = 10;

  Holdoff holdoff(10, {1000ms, 10000ms, [] { return 0.0; }}, clock, metrics);
  const Job blocked_job{.day = 1, .bucket = {"", "b"}, .key = "keyA"};
  holdoff.fail(blocked_job.inflight_key());

  Scheduler scheduler({.config = cfg,
                       .day_seconds = 60,
                       .clock = clock,
                       .store = std::move(store),
                       .queue = queue,
                       .inflight = inflight,
                       .metrics = &metrics,
                       .guard = {.holdoff = &holdoff}});
  ASSERT_TRUE(scheduler.tick(1));
  ASSERT_EQ(queue.size(), 1U);
  auto popped_b = queue.pop();
  ASSERT_TRUE(popped_b.item);
  if (popped_b.item) {
    EXPECT_EQ(popped_b.item->job().key, "keyB");
  }
  EXPECT_EQ(metrics.holdoff_skipped.load(), 1U);

  EXPECT_TRUE(inflight.reserve(blocked_job).has_value());

  clock.advance(2s);
  ASSERT_TRUE(scheduler.tick(1));
  ASSERT_EQ(queue.size(), 1U);
  EXPECT_EQ(pop_job(queue).key, "keyA");
}

TEST(Scheduler, BreakerWaitsBeforePushAndReleasesReservationOnStop) {
  FakePools pools;
  auto store = pools.schedule();
  insert_key(*store, "1..b.0.0", "k1");
  insert_key(*store, "1..b.0.0", "k2");
  JobQueue queue(10);
  InflightSet inflight;
  Metrics metrics;
  CountingSleepClock clock(unix_time(200));
  Config cfg;
  cfg.close_grace_ms = 10000;
  cfg.schedule_page_size = 10;

  Breaker breaker(1, {5000ms, 5000ms, [] { return 1.0; }}, clock, metrics);
  breaker.record_failure();
  ASSERT_TRUE(breaker.is_open());

  Scheduler scheduler({.config = cfg,
                       .day_seconds = 60,
                       .clock = clock,
                       .store = std::move(store),
                       .queue = queue,
                       .inflight = inflight,
                       .metrics = &metrics,
                       .guard = {.breaker = &breaker}});
  ASSERT_TRUE(scheduler.tick(1));
  EXPECT_EQ(clock.total_sleep, 5000ms);
  EXPECT_EQ(queue.size(), 2U);

  // Stop while blocked inside open breaker.
  FakePools pools2;
  auto store2 = pools2.schedule();
  insert_key(*store2, "1..b.0.0", "k1");
  insert_key(*store2, "1..b.0.0", "k2");
  JobQueue queue2(10);
  InflightSet inflight2;
  BlockingSleepClock block_clock(unix_time(200));
  Breaker breaker2(1, {5000ms, 5000ms, [] { return 1.0; }}, block_clock, metrics);
  breaker2.record_failure();
  std::stop_source stop_source;
  std::ostringstream log_buf;
  Logger logger(log_buf);

  Scheduler scheduler2({.config = cfg,
                        .day_seconds = 60,
                        .clock = block_clock,
                        .store = std::move(store2),
                        .queue = queue2,
                        .inflight = inflight2,
                        .metrics = &metrics,
                        .logger = &logger,
                        .guard = {.breaker = &breaker2}});
  std::jthread runner([&] {
    const auto res = scheduler2.tick(1, stop_source.get_token());
    EXPECT_FALSE(res);
    EXPECT_EQ(res.error().kind, ErrorKind::kCancelled);
  });
  block_clock.entered.wait();
  stop_source.request_stop();
  runner.join();

  EXPECT_EQ(queue2.size(), 0U);
  EXPECT_EQ(inflight2.size(), 0U);
  EXPECT_EQ(scheduler2.due_count(), 1U);
  EXPECT_TRUE(log_buf.str().empty());
}

TEST(Scheduler, LimiterThrottlesDispatches) {
  FakePools pools;
  auto store = pools.schedule();
  for (int i = 1; i <= 5; ++i) {
    insert_key(*store, "1..b.0.0", "k" + std::to_string(i));
  }
  JobQueue queue(10);
  InflightSet inflight;
  Metrics metrics;
  CountingSleepClock clock(unix_time(200));
  Limiter limiter(2, clock);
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
                       .guard = {.limiter = &limiter}});
  ASSERT_TRUE(scheduler.tick(1));
  EXPECT_EQ(queue.size(), 5U);
  EXPECT_EQ(clock.total_sleep, 1500ms);
  EXPECT_EQ(metrics.dispatch_throttled.load(), 3U);
}

TEST(Scheduler, StopWhileWaitingForLimiterReleasesReservation) {
  FakePools pools;
  auto store = pools.schedule();
  insert_key(*store, "1..b.0.0", "k1");
  insert_key(*store, "1..b.0.0", "k2");
  JobQueue queue(10);
  InflightSet inflight;
  Metrics metrics;
  std::ostringstream log_buf;
  Logger logger(log_buf);
  BlockingSleepClock block_clock(unix_time(200));
  Limiter limiter(1, block_clock);
  Config cfg;
  cfg.close_grace_ms = 10000;
  cfg.schedule_page_size = 10;

  std::stop_source stop_source;
  Scheduler scheduler({.config = cfg,
                       .day_seconds = 60,
                       .clock = block_clock,
                       .store = std::move(store),
                       .queue = queue,
                       .inflight = inflight,
                       .metrics = &metrics,
                       .logger = &logger,
                       .guard = {.limiter = &limiter}});

  std::jthread runner([&] {
    const auto res = scheduler.tick(1, stop_source.get_token());
    EXPECT_FALSE(res);
    EXPECT_EQ(res.error().kind, ErrorKind::kCancelled);
  });

  block_clock.entered.wait();
  stop_source.request_stop();
  runner.join();

  EXPECT_EQ(queue.size(), 1U);
  EXPECT_EQ(inflight.size(), 1U);
  EXPECT_EQ(metrics.list_error.load(), 0U);
  EXPECT_TRUE(log_buf.str().empty());
  EXPECT_EQ(pop_job(queue).key, "k1");
  EXPECT_EQ(inflight.size(), 0U);
}

TEST(Scheduler, RunsWithoutGuardsAndAppliesHoldoffInRunPass) {
  FakePools pools;
  auto store = pools.schedule();
  insert_key(*store, "1..b.0.0", "kA");
  insert_key(*store, "1..b.0.0", "kB");
  JobQueue queue(10);
  InflightSet inflight;
  Metrics metrics;
  FakeClock clock(unix_time(200));
  Config cfg;
  cfg.close_grace_ms = 10000;
  cfg.schedule_page_size = 10;

  Scheduler unguarded({.config = cfg,
                       .day_seconds = 60,
                       .clock = clock,
                       .store = std::move(store),
                       .queue = queue,
                       .inflight = inflight,
                       .metrics = &metrics});
  ASSERT_TRUE(unguarded.tick(1));
  EXPECT_EQ(queue.size(), 2U);
  EXPECT_EQ(metrics.dispatch_throttled.load(), 0U);
  while (queue.size() > 0) {
    auto item = queue.pop();
    ASSERT_TRUE(item.item);
  }

  Holdoff holdoff(10, {1000ms, 10000ms, [] { return 0.0; }}, clock, metrics);
  const Job blocked_job{.day = 1, .bucket = {"", "b"}, .key = "kA"};
  holdoff.fail(blocked_job.inflight_key());

  auto store2 = pools.schedule();
  Scheduler guarded({.config = cfg,
                     .day_seconds = 60,
                     .clock = clock,
                     .store = std::move(store2),
                     .queue = queue,
                     .inflight = inflight,
                     .metrics = &metrics,
                     .guard = {.holdoff = &holdoff}});
  ASSERT_TRUE(guarded.run_pass({.closed_day = 1}));
  ASSERT_EQ(queue.size(), 1U);
  EXPECT_EQ(pop_job(queue).key, "kB");
}

}  // namespace
}  // namespace tiering::agent
