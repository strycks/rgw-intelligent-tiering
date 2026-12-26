// SPDX-License-Identifier: LGPL-2.1-or-later
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iomanip>
#include <latch>
#include <memory>
#include <mutex>
#include <random>
#include <set>
#include <sstream>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include "../src/page_readers.h"
#include "tiering/agent/config.h"
#include "tiering/agent/job.h"
#include "tiering/agent/metrics.h"
#include "tiering/agent/reaper.h"
#include "tiering/agent/scheduler.h"
#include "tiering/bounded_queue.h"
#include "tiering/clock.h"
#include "tiering/error.h"
#include "tiering/fake_clock.h"
#include "tiering/fake_pools.h"
#include "tiering/store.h"

namespace tiering::agent {
namespace {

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

std::string two_digits(int value) {
  std::ostringstream out;
  out << std::setw(2) << std::setfill('0') << value;
  return out.str();
}

class Gate {
 public:
  void open() {
    {
      const std::scoped_lock lock(mutex_);
      open_ = true;
    }
    cv_.notify_all();
  }
  void wait() {
    std::unique_lock lock(mutex_);
    cv_.wait(lock, [this] { return open_; });
  }

 private:
  std::mutex mutex_;
  std::condition_variable cv_;
  bool open_ = false;
};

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

TEST(SchedulerScale, RandomizedMultiReaderRunPreservesOrderKeysAndReservations) {
  for (std::uint32_t seed : {17U, 42U, 99U}) {
    std::mt19937 rng(seed);
    FakePools pools;
    auto sched_store = pools.schedule();
    auto inserter_store = pools.schedule();
    auto reap_store = pools.schedule();

    constexpr int kDays = 3;
    constexpr int kOidsPerDay = 6;
    std::vector<std::string> all_oids;
    all_oids.reserve(static_cast<std::size_t>(kDays) * static_cast<std::size_t>(kOidsPerDay));
    // Build the expected initial-key sequence directly from the test's own input.
    std::vector<std::tuple<std::int64_t, std::string, std::string>> expected_all_init;
    for (int d = 1; d <= kDays; ++d) {
      for (int i = 0; i < kOidsPerDay; ++i) {
        const std::string oid = std::to_string(d) + "..b" + two_digits(i) + ".0.0";
        all_oids.push_back(oid);
        if ((d == 1 && i == 0) || (i % 3 == 0 && d > 1)) {
          make_empty_oid(*sched_store, oid);
        } else {
          const std::string key = "init-" + std::to_string(d) + "-" + two_digits(i);
          insert_key(*sched_store, oid, key);
          expected_all_init.emplace_back(d, oid, key);
        }
      }
    }

    constexpr int kReaders = 4;
    std::vector<std::unique_ptr<ScheduleStore>> scan_stores;
    std::vector<FakeStore<ScheduleStore>*> raw_scan_stores;
    scan_stores.reserve(kReaders);
    raw_scan_stores.reserve(kReaders);
    std::atomic<int> read_count = 0;
    const int stop_after = std::uniform_int_distribution<int>(10, 16)(rng);
    std::stop_source stop_source;
    std::mutex rng_mutex;

    Gate before_remove;
    Gate inserted_during_remove;
    Gate conflict_done;
    std::atomic<bool> hooked_once = false;
    reap_store->faults.set_hook(FakeOp::RemoveIfVersion,
                                [&](std::size_t, const FakeCall& call) -> Result<FakeAction> {
                                  if (call.oid == "1..b00.0.0" && !hooked_once.exchange(true)) {
                                    before_remove.open();
                                    inserted_during_remove.wait();
                                  }
                                  return FakeAction::Proceed;
                                });

    for (int w = 0; w < kReaders; ++w) {
      auto fs = pools.schedule();
      raw_scan_stores.push_back(fs.get());
      auto page_hook = [&](std::size_t, const FakeCall& call) -> Result<FakeAction> {
        const int n = read_count.fetch_add(1) + 1;
        int action = 0;
        int yields = 0;
        {
          const std::scoped_lock lock(rng_mutex);
          action = std::uniform_int_distribution<int>(0, 9)(rng);
          yields = std::uniform_int_distribution<int>(0, 3)(rng);
        }
        for (int y = 0; y < yields; ++y) {
          std::this_thread::yield();
        }
        if (n == stop_after) {
          stop_source.request_stop();
        }
        if (call.oid != "1..b00.0.0" && call.oid != "1..b01.0.0" && action == 0) {
          return fail(ErrorKind::kTransient, "random read error");
        }
        return FakeAction::Proceed;
      };
      fs->faults.set_hook(FakeOp::Page, page_hook);
      scan_stores.push_back(std::move(fs));
    }

    // Force an insertion between the empty read and conditional removal of 1..b00.0.0.
    std::set<std::pair<std::string, std::string>> inserted_keys;
    std::mutex inserted_mutex;
    std::jthread inserter([&] {
      before_remove.wait();
      const std::string race_key = "race-ins";
      ASSERT_TRUE(inserter_store->insert("1..b00.0.0", {&race_key, 1}));
      {
        const std::scoped_lock lock(inserted_mutex);
        inserted_keys.emplace("1..b00.0.0", race_key);
      }
      inserted_during_remove.open();

      std::mt19937 ins_rng(seed + 1000U);
      for (int i = 0; i < 40; ++i) {
        const auto& oid =
            all_oids[std::uniform_int_distribution<std::size_t>(0, all_oids.size() - 1)(ins_rng)];
        const std::string key = "ins-" + std::to_string(i);
        ASSERT_TRUE(inserter_store->insert(oid, {&key, 1}));
        const std::scoped_lock lock(inserted_mutex);
        inserted_keys.emplace(oid, key);
      }
    });

    Config cfg;
    cfg.close_grace_ms = 0;
    cfg.scheduler_scan_concurrency = kReaders;
    cfg.schedule_page_size = 2;
    FakeClock clock(unix_time(5 * 86400 + 100));
    Metrics metrics;
    JobQueue queue(128);
    InflightSet inflight;
    std::vector<std::unique_ptr<ScheduleStore>> reap_stores;
    reap_stores.push_back(std::move(reap_store));
    Reaper reaper({.stores = std::move(reap_stores),
                   .capacity = 64,
                   .metrics = &metrics,
                   .on_item_done = [&](std::string_view oid) {
                     if (oid == "1..b00.0.0") {
                       conflict_done.open();
                     }
                   }});
    reaper.start();

    Scheduler scheduler({.config = cfg,
                         .day_seconds = 86400,
                         .clock = clock,
                         .store = std::move(sched_store),
                         .scan_stores = std::move(scan_stores),
                         .queue = queue,
                         .inflight = inflight,
                         .metrics = &metrics,
                         .reaper = &reaper});

    const auto tick_res = scheduler.tick(3, stop_source.get_token());
    // Unblock inserter in case stop happened before 1..b00.0.0 reached RemoveIfVersion.
    if (hooked_once.load()) {
      conflict_done.wait();
    } else {
      while (reaper.pending("1..b00.0.0")) {
        if (hooked_once.load()) {
          conflict_done.wait();
          break;
        }
        std::this_thread::yield();
      }
      before_remove.open();
    }
    inserter.join();
    reaper.stop();

    ASSERT_FALSE(tick_res);
    EXPECT_EQ(tick_res.error().kind, ErrorKind::kCancelled);
    EXPECT_GE(metrics.schedule_reap_version_mismatch.load(), 1U);

    // Drain tick 1 while keeping reservations alive so tick 2 emits only remaining keys.
    std::vector<InflightSet::Reservation> held;
    std::vector<Job> tick1_jobs;
    auto check_strict_order = [](const std::vector<Job>& jobs) {
      for (std::size_t i = 1; i < jobs.size(); ++i) {
        const auto oid_prev =
            std::to_string(jobs[i - 1].day) + ".." + jobs[i - 1].bucket.instance + ".0.0";
        const auto oid_cur = std::to_string(jobs[i].day) + ".." + jobs[i].bucket.instance + ".0.0";
        EXPECT_LT(std::tie(jobs[i - 1].day, oid_prev, jobs[i - 1].key),
                  std::tie(jobs[i].day, oid_cur, jobs[i].key));
      }
    };
    while (queue.size() > 0) {
      auto popped = queue.pop();
      ASSERT_TRUE(popped.item.has_value());
      if (popped.item) {
        tick1_jobs.push_back(popped.item->job());
        held.push_back(std::move(*popped.item));
      }
    }
    ASSERT_FALSE(tick1_jobs.empty());
    check_strict_order(tick1_jobs);

    // Resume without errors or cancellation and verify every input init key appears once.
    for (auto* fs : raw_scan_stores) {
      fs->faults.set_hook(FakeOp::Page, {});
    }
    ASSERT_TRUE(scheduler.tick(3));
    std::vector<Job> tick2_jobs;
    while (queue.size() > 0) {
      auto popped = queue.pop();
      ASSERT_TRUE(popped.item.has_value());
      if (popped.item) {
        tick2_jobs.push_back(popped.item->job());
        held.push_back(std::move(*popped.item));
      }
    }
    check_strict_order(tick2_jobs);

    std::vector<std::tuple<std::int64_t, std::string, std::string>> actual_init;
    for (const auto& res : held) {
      const auto& job = res.job();
      if (job.key.starts_with("init-")) {
        const std::string oid = std::to_string(job.day) + ".." + job.bucket.instance + ".0.0";
        actual_init.emplace_back(job.day, oid, job.key);
      }
    }
    std::sort(actual_init.begin(), actual_init.end());
    EXPECT_EQ(actual_init, expected_all_init);

    // Releasing all held reservations must return inflight to zero.
    held.clear();
    EXPECT_EQ(inflight.size(), 0U);

    // No concurrently inserted key may have been lost by conditional removal.
    for (const auto& [oid, key] : inserted_keys) {
      const auto val = pools.get(FakePool::Schedule, oid, key);
      EXPECT_TRUE(val.has_value()) << "lost inserted key " << key << " in " << oid;
    }
  }
}

}  // namespace
}  // namespace tiering::agent
