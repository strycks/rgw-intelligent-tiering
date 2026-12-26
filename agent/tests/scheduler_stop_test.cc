// SPDX-License-Identifier: LGPL-2.1-or-later
#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <functional>
#include <latch>
#include <memory>
#include <mutex>
#include <sstream>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "scheduler_env.h"
#include "tiering/agent/config.h"
#include "tiering/agent/job.h"
#include "tiering/agent/metrics.h"
#include "tiering/agent/scheduler.h"
#include "tiering/error.h"
#include "tiering/fake_clock.h"
#include "tiering/fake_pools.h"
#include "tiering/store.h"

namespace tiering::agent {
namespace {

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

}  // namespace
}  // namespace tiering::agent
