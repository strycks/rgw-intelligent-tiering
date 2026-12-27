// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/agent/reaper.h"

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
#include <sstream>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "tiering/agent/dispatch.h"
#include "tiering/agent/metrics.h"
#include "tiering/bounded_queue.h"
#include "tiering/clock.h"
#include "tiering/error.h"
#include "tiering/fake_clock.h"
#include "tiering/fake_pools.h"
#include "tiering/store.h"

namespace tiering::agent {
namespace {

using namespace std::chrono_literals;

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

struct RecordingClock final : Clock {
  explicit RecordingClock(WallTime start) : clock(start) {}

  FakeClock clock;
  mutable std::mutex mutex;
  std::chrono::nanoseconds total_sleep = 0ns;

  WallTime now() const override { return clock.now(); }

  SteadyTime steady_now() const override { return clock.steady_now(); }

  bool sleep_for(std::chrono::nanoseconds duration, std::stop_token stop) override {
    if (stop.stop_requested()) {
      return false;
    }
    {
      const std::scoped_lock lock(mutex);
      total_sleep += duration;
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

std::uint64_t make_empty_oid(ScheduleStore& store, std::string_view oid) {
  const std::string key = "temp";
  EXPECT_TRUE(store.insert(oid, {&key, 1}));
  EXPECT_TRUE(store.remove_key(oid, key));
  auto page = store.read_page(oid, "", 10);
  EXPECT_TRUE(page);
  return page->version;
}

TEST(Reaper, EnqueueDeduplicatesAndBoundsQueue) {
  FakePools pools;
  auto store = pools.schedule();
  Metrics metrics;
  std::vector<std::unique_ptr<ScheduleStore>> stores;
  stores.push_back(std::move(store));
  Reaper reaper({.stores = std::move(stores), .capacity = 2, .metrics = &metrics});

  EXPECT_EQ(reaper.enqueue("a", 1), ReapStatus::kAccepted);
  EXPECT_EQ(reaper.enqueue("a", 1), ReapStatus::kAlreadyPending);
  EXPECT_EQ(reaper.enqueue("b", 1), ReapStatus::kAccepted);
  EXPECT_EQ(reaper.enqueue("c", 1), ReapStatus::kFull);

  EXPECT_EQ(metrics.schedule_reap_enqueued.load(), 2U);
  EXPECT_EQ(metrics.schedule_reap_queue_full.load(), 1U);
  EXPECT_EQ(metrics.schedule_reap_pending.load(), 2);
  EXPECT_TRUE(reaper.pending("a"));
  EXPECT_FALSE(reaper.pending("c"));
  EXPECT_EQ(reaper.pending_len(), 2U);
}

TEST(Reaper, RemovesEmptyHandlesVersionMismatchAndLogsErrors) {
  FakePools pools;
  auto store = pools.schedule();

  const std::uint64_t ver_a = make_empty_oid(*store, "a");

  const std::uint64_t ver_b = make_empty_oid(*store, "b");
  const std::string k2 = "k2";
  ASSERT_TRUE(store->insert("b", {&k2, 1}));

  const std::uint64_t ver_c = make_empty_oid(*store, "c");

  Metrics metrics;
  std::ostringstream log_buf;
  Logger logger(log_buf);
  FakeClock clock(WallTime{});
  BoundedQueue<std::string> done(8);

  auto* raw_store = store.get();
  std::vector<std::unique_ptr<ScheduleStore>> stores;
  stores.push_back(std::move(store));
  Reaper reaper({
      .stores = std::move(stores),
      .capacity = 10,
      .metrics = &metrics,
      .logger = &logger,
      .clock = &clock,
      .on_item_done = [&](std::string_view oid) { done.try_push(std::string(oid)); },
  });
  reaper.start();

  EXPECT_EQ(reaper.enqueue("a", ver_a), ReapStatus::kAccepted);
  ASSERT_EQ(done.pop().item, "a");

  EXPECT_EQ(reaper.enqueue("b", ver_b), ReapStatus::kAccepted);
  ASSERT_EQ(done.pop().item, "b");

  raw_store->faults.set_hook(FakeOp::RemoveIfVersion,
                             [](std::size_t, const FakeCall& call) -> Result<FakeAction> {
                               if (call.oid == "c") {
                                 return fail(ErrorKind::kTransient, "simulated rados failure");
                               }
                               return FakeAction::Proceed;
                             });
  EXPECT_EQ(reaper.enqueue("c", ver_c), ReapStatus::kAccepted);
  ASSERT_EQ(done.pop().item, "c");

  reaper.stop();

  EXPECT_EQ(metrics.schedule_oid_removed.load(), 1U);
  EXPECT_EQ(metrics.schedule_reap_version_mismatch.load(), 1U);
  EXPECT_EQ(metrics.schedule_reap_errors.load(), 1U);
  EXPECT_EQ(metrics.schedule_reap_pending.load(), 0);

  auto page_a = raw_store->read_page("a", "", 10);
  ASSERT_TRUE(page_a);
  EXPECT_EQ(page_a->version, 0U);

  auto has_b = raw_store->has_key("b", "k2");
  ASSERT_TRUE(has_b);
  EXPECT_TRUE(*has_b);

  auto page_c = raw_store->read_page("c", "", 10);
  ASSERT_TRUE(page_c);
  EXPECT_NE(page_c->version, 0U);

  const std::string log_str = log_buf.str();
  EXPECT_NE(log_str.find(R"("op":"remove_oid")"), std::string::npos);
  EXPECT_NE(log_str.find(R"("level":"warn")"), std::string::npos);
  EXPECT_NE(log_str.find(R"("oid":"c")"), std::string::npos);

  EXPECT_FALSE(reaper.pending("a"));
  EXPECT_FALSE(reaper.pending("b"));
  EXPECT_FALSE(reaper.pending("c"));
}

TEST(Reaper, RateLimitsRemovals) {
  FakePools pools;
  auto store = pools.schedule();
  const std::vector<std::string> oids = {"oid1", "oid2", "oid3", "oid4", "oid5"};
  std::vector<std::uint64_t> versions;
  versions.reserve(oids.size());
  for (const auto& oid : oids) {
    versions.push_back(make_empty_oid(*store, oid));
  }

  RecordingClock clock(WallTime{std::chrono::seconds(1000)});
  Limiter limiter(2, clock);
  Metrics metrics;
  BoundedQueue<std::string> done(10);

  std::vector<std::unique_ptr<ScheduleStore>> stores;
  stores.push_back(std::move(store));
  Reaper reaper({
      .stores = std::move(stores),
      .capacity = 10,
      .limiter = &limiter,
      .metrics = &metrics,
      .on_item_done = [&](std::string_view oid) { done.try_push(std::string(oid)); },
  });
  reaper.start();

  for (std::size_t i = 0; i < oids.size(); ++i) {
    EXPECT_EQ(reaper.enqueue(oids[i], versions[i]), ReapStatus::kAccepted);
  }
  for (std::size_t i = 0; i < oids.size(); ++i) {
    ASSERT_EQ(done.pop().status, PopStatus::kItem);
  }

  reaper.stop();

  EXPECT_EQ(metrics.schedule_oid_removed.load(), 5U);
  EXPECT_EQ(reaper.pending_len(), 0U);
  EXPECT_EQ(metrics.schedule_reap_pending.load(), 0);
  const std::scoped_lock lock(clock.mutex);
  EXPECT_EQ(clock.total_sleep, 1500ms);
}

TEST(Reaper, StopWaitsForActiveRemovalsWithoutStartingQueuedItems) {
  FakePools pools;
  auto st0 = pools.schedule();
  auto st1 = pools.schedule();

  std::atomic<int> running0 = 0;
  std::atomic<int> running1 = 0;
  std::atomic<bool> overlapped = false;
  std::atomic<bool> exited0 = false;
  std::atomic<bool> exited1 = false;
  std::atomic<int> enter_count = 0;
  std::latch entered(2);
  Gate release;

  auto make_hook = [&](std::atomic<int>& running, std::atomic<bool>& exited) {
    return [&](std::size_t, const FakeCall&) -> Result<FakeAction> {
      if (running.fetch_add(1) > 0) {
        overlapped.store(true);
      }
      if (enter_count.fetch_add(1) < 2) {
        entered.count_down();
      }
      release.wait();
      running.fetch_sub(1);
      exited.store(true);
      return FakeAction::Proceed;
    };
  };
  auto* raw0 = st0.get();
  auto* raw1 = st1.get();
  raw0->faults.set_hook(FakeOp::RemoveIfVersion, make_hook(running0, exited0));
  raw1->faults.set_hook(FakeOp::RemoveIfVersion, make_hook(running1, exited1));

  std::vector<std::unique_ptr<ScheduleStore>> stores;
  stores.push_back(std::move(st0));
  stores.push_back(std::move(st1));
  Reaper reaper({.stores = std::move(stores), .capacity = 5});
  for (char c = 'a'; c <= 'e'; ++c) {
    EXPECT_EQ(reaper.enqueue(std::string(1, c), 1), ReapStatus::kAccepted);
  }

  std::stop_source stop_source;
  reaper.start(stop_source.get_token());
  entered.wait();

  stop_source.request_stop();
  std::latch waiter_started(1);
  std::mutex wait_mutex;
  std::condition_variable wait_cv;
  bool wait_done = false;
  bool both_exited_before_return = false;
  std::jthread waiter([&] {
    waiter_started.count_down();
    reaper.wait();
    both_exited_before_return = exited0.load() && exited1.load();
    {
      const std::scoped_lock lock(wait_mutex);
      wait_done = true;
    }
    wait_cv.notify_all();
  });

  waiter_started.wait();
  {
    std::unique_lock lock(wait_mutex);
    EXPECT_FALSE(wait_cv.wait_for(lock, 20ms, [&] { return wait_done; }));
  }

  release.open();
  waiter.join();

  EXPECT_TRUE(wait_done);
  EXPECT_TRUE(both_exited_before_return);
  EXPECT_FALSE(overlapped.load());
  EXPECT_EQ(
      raw0->faults.calls(FakeOp::RemoveIfVersion) + raw1->faults.calls(FakeOp::RemoveIfVersion),
      2U);
  EXPECT_EQ(reaper.pending_len(), 3U);
}

TEST(Reaper, StopWhileWaitingForLimiterLeavesNoErrorOrDiag) {
  FakePools pools;
  auto store = pools.schedule();
  const std::uint64_t ver1 = make_empty_oid(*store, "oid1");
  const std::uint64_t ver2 = make_empty_oid(*store, "oid2");

  BlockingSleepClock clock(WallTime{std::chrono::seconds(1000)});
  Limiter limiter(1, clock);
  Metrics metrics;
  std::ostringstream log_buf;
  Logger logger(log_buf);
  BoundedQueue<std::string> done(4);

  std::vector<std::unique_ptr<ScheduleStore>> stores;
  stores.push_back(std::move(store));
  Reaper reaper({
      .stores = std::move(stores),
      .capacity = 4,
      .limiter = &limiter,
      .metrics = &metrics,
      .logger = &logger,
      .clock = &clock,
      .on_item_done = [&](std::string_view oid) { done.try_push(std::string(oid)); },
  });
  ASSERT_EQ(reaper.enqueue("oid1", ver1), ReapStatus::kAccepted);
  reaper.start();
  ASSERT_EQ(done.pop().item, "oid1");

  ASSERT_EQ(reaper.enqueue("oid2", ver2), ReapStatus::kAccepted);
  clock.entered.wait();
  reaper.stop();

  EXPECT_EQ(metrics.schedule_oid_removed.load(), 1U);
  EXPECT_EQ(metrics.schedule_reap_errors.load(), 0U);
  EXPECT_EQ(metrics.schedule_reap_pending.load(), 0);
  EXPECT_FALSE(reaper.pending("oid2"));
  EXPECT_TRUE(log_buf.str().empty());
}

TEST(Reaper, StartFailureCleansUpAndAllowsRetry) {
  FakePools pools;
  auto st0 = pools.schedule();
  auto st1 = pools.schedule();
  const std::uint64_t ver = make_empty_oid(*st0, "a");

  std::vector<std::unique_ptr<ScheduleStore>> stores;
  stores.push_back(std::move(st0));
  stores.push_back(std::move(st1));

  Metrics metrics;
  BoundedQueue<std::string> done(4);
  int starts = 0;
  auto starter = [&](std::function<void(std::stop_token)> fn) -> std::jthread {
    ++starts;
    if (starts == 2) {
      throw std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again),
                              "simulated worker start failure");
    }
    return std::jthread(std::move(fn));
  };

  Reaper reaper({
      .stores = std::move(stores),
      .capacity = 4,
      .metrics = &metrics,
      .thread_starter = starter,
      .on_item_done = [&](std::string_view oid) { done.try_push(std::string(oid)); },
  });
  ASSERT_EQ(reaper.enqueue("a", ver), ReapStatus::kAccepted);

  EXPECT_THROW(reaper.start(), std::system_error);
  EXPECT_EQ(starts, 2);

  // Retry start() after cleanup: workers must launch and process the queued object.
  reaper.start();
  EXPECT_EQ(starts, 4);
  ASSERT_EQ(done.pop().item, "a");
  reaper.stop();
  EXPECT_EQ(metrics.schedule_oid_removed.load(), 1U);
  EXPECT_EQ(reaper.pending_len(), 0U);
}

TEST(Reaper, KeepsPendingGaugeConsistentUnderConcurrency) {
  for (int round = 0; round < 50; ++round) {
    FakePools pools;
    std::vector<std::unique_ptr<ScheduleStore>> stores;
    stores.reserve(4);
    for (int i = 0; i < 4; ++i) {
      stores.push_back(pools.schedule());
    }

    Metrics metrics;
    BoundedQueue<std::string> done(800);
    Reaper reaper({
        .stores = std::move(stores),
        .capacity = 1000,
        .metrics = &metrics,
        .on_item_done = [&](std::string_view oid) { done.try_push(std::string(oid)); },
    });

    {
      std::vector<std::jthread> producers;
      producers.reserve(8);
      for (int g = 0; g < 8; ++g) {
        producers.emplace_back([&, g] {
          for (int i = 0; i < 100; ++i) {
            const std::string oid = "1..g" + std::to_string(g) + ".0." + std::to_string(i);
            EXPECT_EQ(reaper.enqueue(oid, 1), ReapStatus::kAccepted);
          }
        });
      }
    }

    EXPECT_EQ(metrics.schedule_reap_pending.load(), 800);
    EXPECT_EQ(reaper.pending_len(), 800U);

    reaper.start();
    for (int i = 0; i < 800; ++i) {
      ASSERT_EQ(done.pop().status, PopStatus::kItem);
    }
    reaper.stop();

    EXPECT_EQ(metrics.schedule_reap_pending.load(), 0);
    EXPECT_EQ(reaper.pending_len(), 0U);
    EXPECT_EQ(metrics.schedule_oid_removed.load(), 800U);
  }
}

}  // namespace
}  // namespace tiering::agent
