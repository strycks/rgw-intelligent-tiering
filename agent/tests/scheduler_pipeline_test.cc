// SPDX-License-Identifier: LGPL-2.1-or-later
#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <latch>
#include <memory>
#include <mutex>
#include <sstream>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "../src/page_readers.h"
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

TEST(SchedulerScale, ReaderStartFailureUnwindsWithoutDeadlock) {
  FakePools pools;
  std::vector<std::unique_ptr<ScheduleStore>> scan_stores;
  scan_stores.push_back(pools.schedule());
  scan_stores.push_back(pools.schedule());

  Config cfg;
  cfg.scheduler_scan_concurrency = 2;
  cfg.schedule_page_size = 10;
  FakeClock clock(unix_time(2 * 86400 + 100));
  JobQueue queue(10);
  InflightSet inflight;

  int starts = 0;
  auto starter = [&](std::function<void(std::stop_token)> fn) -> std::jthread {
    ++starts;
    if (starts == 2) {
      throw std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again),
                              "simulated thread start failure");
    }
    return std::jthread(std::move(fn));
  };

  EXPECT_THROW(Scheduler({.config = cfg,
                          .day_seconds = 86400,
                          .clock = clock,
                          .store = pools.schedule(),
                          .scan_stores = std::move(scan_stores),
                          .queue = queue,
                          .inflight = inflight,
                          .thread_starter = starter}),
               std::system_error);
  EXPECT_EQ(starts, 2);
}

TEST(SchedulerScale, PipelineDispatchesInOrderWithinWindow) {
  FakePools pools;
  auto base_store = pools.schedule();
  for (int i = 0; i < 12; ++i) {
    insert_key(*base_store, "1..b" + two_digits(i) + ".0.0", "k" + two_digits(i));
  }

  constexpr int kReaders = 4;
  std::vector<std::unique_ptr<ScheduleStore>> scan_stores;
  scan_stores.reserve(kReaders);

  std::atomic<int> active = 0;
  std::atomic<int> max_active = 0;
  std::atomic<bool> window_violation = false;
  std::array<Gate, 12> started;
  std::array<Gate, 12> release;
  std::array<Gate, 12> published;

  Config cfg;
  cfg.scheduler_scan_concurrency = kReaders;
  cfg.schedule_page_size = 10;
  FakeClock clock(unix_time(2 * 86400 + 100));
  Metrics metrics;
  JobQueue queue(100);
  InflightSet inflight;

  for (int w = 0; w < kReaders; ++w) {
    auto fs = pools.schedule();
    fs->faults.set_hook(FakeOp::Page, [&](std::size_t, const FakeCall& call) -> Result<FakeAction> {
      const int cur = active.fetch_add(1) + 1;
      int prev = max_active.load();
      while (cur > prev && !max_active.compare_exchange_weak(prev, cur)) {
      }
      const int idx = std::stoi(std::string(call.oid.substr(4, 2)));
      if (idx >= static_cast<int>(queue.size()) + kReaders) {
        window_violation.store(true);
      }
      started[static_cast<std::size_t>(idx)].open();
      release[static_cast<std::size_t>(idx)].wait();
      active.fetch_sub(1);
      return FakeAction::Proceed;
    });
    scan_stores.push_back(std::move(fs));
  }

  Scheduler scheduler({.config = cfg,
                       .day_seconds = 86400,
                       .clock = clock,
                       .store = std::move(base_store),
                       .scan_stores = std::move(scan_stores),
                       .queue = queue,
                       .inflight = inflight,
                       .metrics = &metrics,
                       .on_page_published = [&](std::string_view oid) {
                         const int idx = std::stoi(std::string(oid.substr(4, 2)));
                         published[static_cast<std::size_t>(idx)].open();
                       }});

  Result<void> tick_result;
  std::jthread tick_thread([&] { tick_result = scheduler.tick(1); });

  for (std::size_t win = 0; win < 3; ++win) {
    const std::size_t base = win * kReaders;
    for (std::size_t i = 0; i < kReaders; ++i) {
      started[base + i].wait();
    }
    for (std::size_t i = kReaders; i > 0; --i) {
      release[base + i - 1].open();
      published[base + i - 1].wait();
    }
  }
  tick_thread.join();

  ASSERT_TRUE(tick_result);
  EXPECT_FALSE(window_violation.load());
  EXPECT_LE(max_active.load(), kReaders);
  ASSERT_EQ(queue.size(), 12U);
  for (int i = 0; i < 12; ++i) {
    const auto job = pop_job(queue);
    EXPECT_EQ(job.bucket.instance, "b" + two_digits(i));
    EXPECT_EQ(job.key, "k" + two_digits(i));
  }
}

TEST(SchedulerScale, PipelineKeepsOrderAcrossReverseCompletionMultiPageAndError) {
  FakePools pools;
  auto sched_store = pools.schedule();
  auto* raw_sched = sched_store.get();

  for (int i = 0; i < 5; ++i) {
    insert_key(*sched_store, "1..b00.0.0", "a" + std::to_string(i));
  }
  insert_key(*sched_store, "1..b01.0.0", "b0");
  insert_key(*sched_store, "1..b02.0.0", "c0");
  insert_key(*sched_store, "1..b02.0.0", "c1");
  insert_key(*sched_store, "1..b03.0.0", "d0");

  constexpr int kReaders = 4;
  std::array<Gate, kReaders> started;
  std::array<Gate, kReaders> release;
  std::array<Gate, kReaders> published;
  std::vector<std::unique_ptr<ScheduleStore>> scan_stores;
  scan_stores.reserve(kReaders);

  for (int w = 0; w < kReaders; ++w) {
    auto fs = pools.schedule();
    fs->faults.set_hook(FakeOp::Page, [&](std::size_t, const FakeCall& call) -> Result<FakeAction> {
      const auto idx = static_cast<std::size_t>(std::stoi(std::string(call.oid.substr(4, 2))));
      started[idx].open();
      release[idx].wait();
      if (idx == 1) {
        return fail(ErrorKind::kTransient, "simulated reader error");
      }
      return FakeAction::Proceed;
    });
    scan_stores.push_back(std::move(fs));
  }

  JobQueue queue(32);
  InflightSet inflight;
  Metrics metrics;
  std::ostringstream log_buf;
  Logger logger(log_buf);
  FakeClock clock(unix_time(2 * 86400 + 100));
  Config cfg;
  cfg.close_grace_ms = 0;
  cfg.scheduler_scan_concurrency = kReaders;
  cfg.schedule_page_size = 2;

  bool checked_followup = false;
  raw_sched->faults.set_hook(FakeOp::Page,
                             [&](std::size_t, const FakeCall& call) -> Result<FakeAction> {
                               if (call.oid == "1..b00.0.0" && call.key == "a3") {
                                 checked_followup = true;
                                 // Only a0..a3 may be queued before the final follow-up page.
                                 EXPECT_EQ(queue.size(), 4U);
                               }
                               return FakeAction::Proceed;
                             });

  Scheduler scheduler({.config = cfg,
                       .day_seconds = 86400,
                       .clock = clock,
                       .store = std::move(sched_store),
                       .scan_stores = std::move(scan_stores),
                       .queue = queue,
                       .inflight = inflight,
                       .metrics = &metrics,
                       .logger = &logger,
                       .on_page_published = [&](std::string_view oid) {
                         const auto idx =
                             static_cast<std::size_t>(std::stoi(std::string(oid.substr(4, 2))));
                         published[idx].open();
                       }});

  Result<void> tick_result;
  std::jthread tick_thread([&] { tick_result = scheduler.tick(1); });

  for (std::size_t i = 0; i < kReaders; ++i) {
    started[i].wait();
  }
  for (std::size_t i = kReaders; i > 0; --i) {
    release[i - 1].open();
    published[i - 1].wait();
  }
  tick_thread.join();

  ASSERT_TRUE(tick_result);
  EXPECT_TRUE(checked_followup);
  EXPECT_EQ(metrics.list_error.load(), 1U);
  EXPECT_EQ(scheduler.due_count(), 4U);
  const std::string log_str = log_buf.str();
  EXPECT_NE(log_str.find(R"("op":"read_page")"), std::string::npos);
  EXPECT_NE(log_str.find(R"("level":"warn")"), std::string::npos);
  EXPECT_NE(log_str.find(R"("oid":"1..b01.0.0")"), std::string::npos);

  const std::vector<std::pair<std::string, std::string>> expected = {
      {"b00", "a0"}, {"b00", "a1"}, {"b00", "a2"}, {"b00", "a3"},
      {"b00", "a4"}, {"b02", "c0"}, {"b02", "c1"}, {"b03", "d0"},
  };
  ASSERT_EQ(queue.size(), expected.size());
  for (const auto& [instance, key] : expected) {
    const auto job = pop_job(queue);
    EXPECT_EQ(job.bucket.instance, instance);
    EXPECT_EQ(job.key, key);
  }
}

TEST(SchedulerScale, StopWhileReadersBlockedDrainsReadersAndKeepsCache) {
  FakePools pools;
  auto base_store = pools.schedule();
  for (int i = 0; i < 12; ++i) {
    insert_key(*base_store, "1..b" + two_digits(i) + ".0.0", "k" + two_digits(i));
  }

  constexpr int kReaders = 4;
  std::vector<std::unique_ptr<ScheduleStore>> scan_stores;
  scan_stores.reserve(kReaders);

  std::atomic<int> running = 0;
  std::latch all_ready(kReaders);
  std::stop_source stop_source;
  std::mutex wait_mutex;
  std::condition_variable_any wait_cv;

  for (int w = 0; w < kReaders; ++w) {
    auto fs = pools.schedule();
    fs->faults.set_hook(FakeOp::Page, [&](std::size_t, const FakeCall&) -> Result<FakeAction> {
      running.fetch_add(1);
      all_ready.count_down();
      std::unique_lock lock(wait_mutex);
      wait_cv.wait(lock, stop_source.get_token(), [] { return false; });
      running.fetch_sub(1);
      return fail(ErrorKind::kCancelled, "stopped");
    });
    scan_stores.push_back(std::move(fs));
  }

  Config cfg;
  cfg.scheduler_scan_concurrency = kReaders;
  cfg.schedule_page_size = 10;
  FakeClock clock(unix_time(2 * 86400 + 100));
  Metrics metrics;
  std::ostringstream log_buf;
  Logger logger(log_buf);
  JobQueue queue(100);
  InflightSet inflight;

  Scheduler scheduler({.config = cfg,
                       .day_seconds = 86400,
                       .clock = clock,
                       .store = std::move(base_store),
                       .scan_stores = std::move(scan_stores),
                       .queue = queue,
                       .inflight = inflight,
                       .metrics = &metrics,
                       .logger = &logger});

  Result<void> tick_result;
  std::jthread tick_thread([&] { tick_result = scheduler.tick(1, stop_source.get_token()); });

  all_ready.wait();
  stop_source.request_stop();
  tick_thread.join();

  ASSERT_FALSE(tick_result);
  EXPECT_EQ(tick_result.error().kind, ErrorKind::kCancelled);
  EXPECT_EQ(running.load(), 0);
  EXPECT_EQ(metrics.schedule_due_oids.load(), 12);
  EXPECT_EQ(metrics.list_error.load(), 0U);
  EXPECT_EQ(inflight.size(), 0U);
  EXPECT_TRUE(log_buf.str().empty());
}

TEST(SchedulerScale, ClearsDueGaugeWhenRelistBecomesEmpty) {
  Config cfg;
  cfg.schedule_page_size = 10;
  FakeClock clock(unix_time(3 * 86400 + 100));

  // Part 1: relist becomes empty.
  {
    FakePools pools;
    auto store = pools.schedule();
    auto* raw_store = store.get();
    insert_key(*store, "1..b.0.0", "k1");
    Metrics metrics;
    JobQueue queue(10);
    InflightSet inflight;
    Scheduler scheduler({.config = cfg,
                         .day_seconds = 86400,
                         .clock = clock,
                         .store = std::move(store),
                         .queue = queue,
                         .inflight = inflight,
                         .metrics = &metrics});
    ASSERT_TRUE(scheduler.tick(1));
    EXPECT_EQ(metrics.schedule_due_oids.load(), 1);

    ASSERT_TRUE(raw_store->remove_object("1..b.0.0"));
    const std::size_t before = raw_store->faults.calls(FakeOp::List);
    ASSERT_TRUE(scheduler.tick(2));
    EXPECT_EQ(raw_store->faults.calls(FakeOp::List), before + 1);
    EXPECT_EQ(metrics.schedule_due_oids.load(), 0);
  }

  // Part 2: initial tick on empty store resets gauge.
  {
    FakePools pools;
    auto store = pools.schedule();
    Metrics metrics;
    metrics.schedule_due_oids = 5;
    JobQueue queue(10);
    InflightSet inflight;
    Scheduler scheduler({.config = cfg,
                         .day_seconds = 86400,
                         .clock = clock,
                         .store = std::move(store),
                         .queue = queue,
                         .inflight = inflight,
                         .metrics = &metrics});
    ASSERT_TRUE(scheduler.tick(1));
    EXPECT_EQ(metrics.schedule_due_oids.load(), 0);
  }
}

TEST(SchedulerScale, PageReadersSkipsQueuedReadAfterBatchStop) {
  FakePools pools;
  auto store = pools.schedule();
  auto* raw_store = store.get();
  insert_key(*store, "1..b00.0.0", "k0");
  insert_key(*store, "1..b01.0.0", "k1");

  Gate started;
  Gate release;
  Gate published0;
  Gate published1;
  raw_store->faults.set_hook(FakeOp::Page,
                             [&](std::size_t, const FakeCall& call) -> Result<FakeAction> {
                               if (call.oid == "1..b00.0.0") {
                                 started.open();
                                 release.wait();
                               }
                               return FakeAction::Proceed;
                             });

  std::vector<std::unique_ptr<ScheduleStore>> stores;
  stores.push_back(std::move(store));
  PageReaders readers(std::move(stores), {}, [&](std::string_view oid) {
    if (oid == "1..b00.0.0") {
      published0.open();
    } else if (oid == "1..b01.0.0") {
      published1.open();
    }
  });

  std::stop_source stop_source;
  auto batch = std::make_shared<PageReaders::Batch>(2, stop_source.get_token());
  readers.submit(batch, 0, "1..b00.0.0", 10);
  readers.submit(batch, 1, "1..b01.0.0", 10);

  started.wait();
  stop_source.request_stop();
  release.open();
  published0.wait();
  published1.wait();
  readers.cancel_and_drain(*batch);

  EXPECT_EQ(raw_store->faults.calls(FakeOp::Page), 1U);
  const auto& result = batch->results[1];
  ASSERT_TRUE(result.has_value());
  if (result.has_value()) {
    EXPECT_FALSE(*result);
    EXPECT_EQ(result->error().kind, ErrorKind::kCancelled);
  }
}

}  // namespace
}  // namespace tiering::agent
