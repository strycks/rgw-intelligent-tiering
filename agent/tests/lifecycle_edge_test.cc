// SPDX-License-Identifier: LGPL-2.1-or-later
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <future>
#include <ios>
#include <latch>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <ostream>
#include <random>
#include <stdexcept>
#include <stop_token>
#include <streambuf>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "lifecycle_env.h"
#include "tiering/agent/config.h"
#include "tiering/agent/control_cache.h"
#include "tiering/agent/dispatch.h"
#include "tiering/agent/job.h"
#include "tiering/agent/lane.h"
#include "tiering/agent/lifecycle.h"
#include "tiering/agent/metrics.h"
#include "tiering/agent/pending_cache.h"
#include "tiering/agent/reaper.h"
#include "tiering/agent/scheduler.h"
#include "tiering/agent/thread_group.h"
#include "tiering/agent/worker.h"
#include "tiering/bounded_queue.h"
#include "tiering/clock.h"
#include "tiering/error.h"
#include "tiering/fake_pools.h"
#include "tiering/store.h"
#include "tiering/transition.h"

namespace tiering::agent {

struct ThreadGroupTestPeer {
  static std::size_t slots(const ThreadGroup& group) { return group.threads_.size(); }
};

struct ReaperTestPeer {
  static std::stop_token stop_token(const Reaper& reaper) {
    return reaper.stop_source_.get_token();
  }
};

TEST(ThreadGroup, AllocatesSlotBeforeCallingStarter) {
  ThreadGroup group;
  group.start(
      [&](std::function<void(std::stop_token)> fn) {
        EXPECT_EQ(ThreadGroupTestPeer::slots(group), 1U);
        return std::jthread(std::move(fn));
      },
      [](const std::stop_token&) {});
  group.join();
}

}  // namespace tiering::agent

namespace tiering::agent::lifecycle_test {
namespace {

TEST(Lifecycle, RunDropLogSummaryFlushedAfterJobs) {
  ControlledClock clock{WallTime(300s)};
  FakePools pools;
  Config cfg = base_config();
  cfg.shutdown_grace_ms = 1000;

  auto ctl = pools.control();
  ASSERT_TRUE(ctl->create({"", "b1"}, {"b1", 0, 1, "ACTIVE", 1, {}}));
  for (const char* key : {"r1", "r2"}) {
    seed_state(pools, ".b1.0.0", key, {1, 2.0, 2, 3, 2, false, {}});
    pools.set(FakePool::Schedule, "3..b1.0.0", key, "1");
    pools.set(FakePool::Counter, ".b1.0.1.0", key, "4");
  }
  for (const char* key : {"d1", "d2", "d3", "d4", "d5"}) {
    pools.set(FakePool::State, ".b1.0.0", key, "x");
    pools.set(FakePool::Schedule, "3..b1.0.0", key, "1");
  }

  FakeTransition client;
  Metrics metrics;
  InflightSet inflight;
  ControlCache controls;
  PendingCache pending;
  Backoff backoff{1ms, 2ms, [] { return 0.0; }};
  Breaker breaker(0, backoff, clock, metrics);
  Holdoff holdoff(0, backoff, clock, metrics);
  DropLogLimiter drop_log(3600000, 1, metrics);
  SafeBuffer buf;
  std::ostream out(&buf);
  Logger logger(out);
  WorkerShared shared{cfg,      60,       {1},     clock,   client,  metrics,
                      inflight, controls, pending, breaker, holdoff, {}};
  Worker worker(shared, {pools.state(), pools.counter(), pools.schedule(), pools.control(),
                         [id = 0ULL]() mutable { return ++id; }});
  JobQueue queue(50);
  Scheduler sched({.config = cfg,
                   .day_seconds = 60,
                   .clock = clock,
                   .store = pools.schedule(),
                   .queue = queue,
                   .inflight = inflight,
                   .metrics = &metrics});

  std::stop_source stop;
  std::jthread runner([&] {
    const auto res = run({.config = cfg,
                          .clock = clock,
                          .scheduler = sched,
                          .workers = {&worker},
                          .queue = queue,
                          .inflight = inflight,
                          .worker_shared = shared,
                          .metrics = &metrics,
                          .logger = &logger,
                          .drop_log = &drop_log},
                         stop.get_token());
    EXPECT_TRUE(res.has_value());
  });

  while (metrics.result_committed.load() != 2 || metrics.result_dropped.load() != 5) {
    std::this_thread::yield();
  }
  stop.request_stop();
  runner.join();

  const auto lines = buf.parse_lines();
  int max_job_idx = -1;
  int dropped_jobs = 0;
  int committed_jobs = 0;
  std::vector<nlohmann::json> summaries;
  for (std::size_t i = 0; i < lines.size(); ++i) {
    if (lines[i]["event"] == "job") {
      max_job_idx = static_cast<int>(i);
      if (lines[i]["result"] == "dropped") {
        ++dropped_jobs;
        EXPECT_EQ(lines[i]["drop_reason"], "state_corrupt");
      } else if (lines[i]["result"] == "committed") {
        ++committed_jobs;
      }
    } else if (lines[i]["event"] == "drop_summary") {
      summaries.push_back(lines[i]);
      EXPECT_GT(static_cast<int>(i), max_job_idx);
    }
  }
  EXPECT_EQ(dropped_jobs, 1);
  EXPECT_EQ(committed_jobs, 2);
  ASSERT_EQ(summaries.size(), 1U);
  EXPECT_EQ(summaries[0]["drop_reason"], "state_corrupt");
  EXPECT_EQ(summaries[0]["interval_ms"], 3600000);
  EXPECT_EQ(summaries[0]["logged"], 1);
  EXPECT_EQ(summaries[0]["suppressed"], 4);
  EXPECT_EQ(metrics.job_log_suppressed.load(), 4U);
}

TEST(Lifecycle, RunDropLogPeriodicFlushAndMissedTicks) {
  ControlledClock clock{WallTime(200s)};
  FakePools pools;
  Config cfg = base_config();
  cfg.shutdown_grace_ms = 1000;
  cfg.metrics_interval_ms = 100;

  FakeTransition client;
  Metrics metrics;
  InflightSet inflight;
  ControlCache controls;
  PendingCache pending;
  Backoff backoff{1ms, 2ms, [] { return 0.0; }};
  Breaker breaker(0, backoff, clock, metrics);
  Holdoff holdoff(0, backoff, clock, metrics);
  DropLogLimiter drop_log(100, 1, metrics);
  SafeBuffer buf;
  std::ostream out(&buf);
  Logger logger(out);
  WorkerShared shared{cfg,      60,       {1},     clock,   client,  metrics,
                      inflight, controls, pending, breaker, holdoff, {}};
  Worker worker(shared, {pools.state(), pools.counter(), pools.schedule(), pools.control(),
                         [id = 0ULL]() mutable { return ++id; }});
  JobQueue queue(64);
  Scheduler sched({.config = cfg,
                   .day_seconds = 60,
                   .clock = clock,
                   .store = pools.schedule(),
                   .queue = queue,
                   .inflight = inflight,
                   .metrics = &metrics});

  std::stop_source stop;
  std::jthread runner([&] {
    const auto res = run({.config = cfg,
                          .clock = clock,
                          .scheduler = sched,
                          .workers = {&worker},
                          .queue = queue,
                          .inflight = inflight,
                          .worker_shared = shared,
                          .metrics = &metrics,
                          .logger = &logger,
                          .drop_log = &drop_log},
                         stop.get_token());
    EXPECT_TRUE(res.has_value());
  });

  // Wait until drop summary, metrics and scheduler are all waiting on the clock.
  while (clock.waiter_count() < 3) {
    std::this_thread::yield();
  }

  for (int batch = 0; batch < 2; ++batch) {
    for (int i = 0; i < 5; ++i) {
      ASSERT_EQ(
          queue.push(must_reserve(
              inflight,
              {1, {"", "b_missing"}, 0, 0, "d" + std::to_string(batch) + "_" + std::to_string(i)})),
          PushStatus::kAccepted);
    }
    const auto want_dropped = static_cast<std::uint64_t>(batch + 1) * 5U;
    while (metrics.result_dropped.load() < want_dropped) {
      std::this_thread::yield();
    }
    while (clock.waiter_count() < 3) {
      std::this_thread::yield();
    }
    // Jump ahead by 5 intervals; timers must fire only once (never catch up missed ticks).
    clock.advance(500ms);
    const auto want_summaries = static_cast<std::size_t>(batch) + 1U;
    while (true) {
      std::size_t summaries = 0;
      std::size_t metrics_lines = 0;
      for (const auto& entry : buf.parse_lines()) {
        if (entry["event"] == "drop_summary") {
          ++summaries;
        } else if (entry["event"] == "metrics") {
          ++metrics_lines;
        }
      }
      if (summaries >= want_summaries && metrics_lines >= want_summaries) {
        EXPECT_EQ(summaries, want_summaries);
        EXPECT_EQ(metrics_lines, want_summaries);
        break;
      }
      std::this_thread::yield();
    }
  }

  stop.request_stop();
  runner.join();

  std::uint64_t sum_logged = 0;
  std::uint64_t sum_suppressed = 0;
  std::uint64_t job_drops = 0;
  for (const auto& entry : buf.parse_lines()) {
    if (entry["event"] == "job" && entry["drop_reason"] == "control_missing") {
      ++job_drops;
    } else if (entry["event"] == "drop_summary" && entry["drop_reason"] == "control_missing") {
      EXPECT_LE(entry["logged"].get<std::uint64_t>(), 1U);
      sum_logged += entry["logged"].get<std::uint64_t>();
      sum_suppressed += entry["suppressed"].get<std::uint64_t>();
    }
  }
  EXPECT_EQ(sum_logged + sum_suppressed, 10U);
  EXPECT_EQ(sum_logged, job_drops);
  EXPECT_EQ(metrics.job_log_suppressed.load(), sum_suppressed);
}

TEST(Lifecycle, OnceIgnoresDropLogLimiter) {
  ControlledClock clock{WallTime(150s)};
  FakePools pools;
  Config cfg = base_config();
  for (int i = 0; i < 10; ++i) {
    pools.set(FakePool::Schedule, "1..b_missing.0.0", "k" + std::to_string(i), "1");
  }

  FakeTransition client;
  Metrics metrics;
  InflightSet inflight;
  ControlCache controls;
  PendingCache pending;
  Backoff backoff{1ms, 2ms, [] { return 0.0; }};
  Breaker breaker(0, backoff, clock, metrics);
  Holdoff holdoff(0, backoff, clock, metrics);
  DropLogLimiter drop_log(60000, 2, metrics);
  SafeBuffer buf;
  std::ostream out(&buf);
  Logger logger(out);
  WorkerShared shared{cfg,      60,       {1},     clock,   client,  metrics,
                      inflight, controls, pending, breaker, holdoff, {}};
  Worker worker(shared, {pools.state(), pools.counter(), pools.schedule(), pools.control(),
                         [id = 0ULL]() mutable { return ++id; }});
  JobQueue queue(20);
  Scheduler sched({.config = cfg,
                   .day_seconds = 60,
                   .clock = clock,
                   .store = pools.schedule(),
                   .queue = queue,
                   .inflight = inflight,
                   .metrics = &metrics});

  const auto res = once({.config = cfg,
                         .clock = clock,
                         .scheduler = sched,
                         .workers = {&worker},
                         .queue = queue,
                         .inflight = inflight,
                         .worker_shared = shared,
                         .metrics = &metrics,
                         .logger = &logger,
                         .drop_log = &drop_log},
                        {.closed_day = 1}, {});

  EXPECT_EQ(res.status, OnceStatus::kOk);
  EXPECT_EQ(res.summary.dropped, 10U);
  int jobs = 0;
  int summaries = 0;
  for (const auto& entry : buf.parse_lines()) {
    if (entry["event"] == "job") {
      ++jobs;
    } else if (entry["event"] == "drop_summary") {
      ++summaries;
    }
  }
  EXPECT_EQ(jobs, 10);
  EXPECT_EQ(summaries, 0);
  EXPECT_EQ(metrics.job_log_suppressed.load(), 0U);
}

TEST(Lifecycle, RunStopsReaperAfterSchedulerAndPreservesPendingCount) {
  ControlledClock clock{WallTime(200s)};
  FakePools pools;
  Config cfg = base_config();
  cfg.shutdown_grace_ms = 50;

  auto reap_store = pools.schedule();
  std::latch entered(1);
  std::latch release(1);
  reap_store->faults.set_hook(FakeOp::RemoveIfVersion, [&](std::size_t, const FakeCall&) {
    entered.count_down();
    release.wait();
    return FakeAction::Proceed;
  });

  std::vector<std::unique_ptr<ScheduleStore>> stores;
  stores.push_back(std::move(reap_store));
  Metrics metrics;
  SafeBuffer buf;
  std::ostream out(&buf);
  Logger logger(out);
  Reaper reaper({.stores = std::move(stores),
                 .capacity = 10,
                 .metrics = &metrics,
                 .logger = &logger,
                 .clock = &clock});
  EXPECT_EQ(reaper.enqueue("1..a.0.0", 1), ReapStatus::kAccepted);
  EXPECT_EQ(reaper.enqueue("1..b.0.0", 1), ReapStatus::kAccepted);
  EXPECT_EQ(reaper.enqueue("1..c.0.0", 1), ReapStatus::kAccepted);

  JobQueue queue(10);
  InflightSet inflight;
  Scheduler sched({.config = cfg,
                   .day_seconds = 60,
                   .clock = clock,
                   .store = pools.schedule(),
                   .queue = queue,
                   .inflight = inflight,
                   .metrics = &metrics});

  std::stop_source stop;
  std::latch run_done(1);
  SharedFixture wiring(cfg, clock, metrics, inflight);
  std::jthread runner([&] {
    const auto res = run({.config = cfg,
                          .clock = clock,
                          .scheduler = sched,
                          .reaper = &reaper,
                          .queue = queue,
                          .inflight = inflight,
                          .worker_shared = wiring.shared,
                          .metrics = &metrics,
                          .logger = &logger},
                         stop.get_token());
    EXPECT_TRUE(res.has_value());
    run_done.count_down();
  });

  entered.wait();
  std::mutex stop_mu;
  std::condition_variable stop_cv;
  bool reaper_stopped = false;
  std::stop_callback on_reaper_stop(ReaperTestPeer::stop_token(reaper), [&] {
    {
      const std::scoped_lock lock(stop_mu);
      reaper_stopped = true;
    }
    stop_cv.notify_all();
  });

  stop.request_stop();
  {
    std::unique_lock lock(stop_mu);
    ASSERT_TRUE(stop_cv.wait_for(lock, 5s, [&] { return reaper_stopped; }));
  }
  EXPECT_FALSE(run_done.try_wait());

  release.count_down();
  run_done.wait();

  EXPECT_EQ(reaper.pending_len(), 2U);
  const auto snap = metrics.snapshot(clock.now(), 0, 0);
  EXPECT_EQ(snap.schedule_reap_pending, 2);
}

TEST(Lifecycle, RunRecordsExactShutdownOrderAndDoesNotWaitForUnusedGrace) {
  ControlledClock clock{WallTime(300s)};
  FakePools pools;
  Config cfg = base_config();
  cfg.shutdown_grace_ms = 60000;
  cfg.transition_lane_size = 1;
  cfg.transition_lane_capacity = 2;

  std::mutex order_mu;
  std::vector<std::string> order;
  auto record = [&](const std::string& step) {
    const std::scoped_lock lock(order_mu);
    order.push_back(step);
  };

  std::latch sched_entered(1);
  std::latch sched_release(1);
  auto sched_store = pools.schedule();
  sched_store->faults.set_hook(FakeOp::List, [&](std::size_t, const FakeCall&) {
    sched_entered.count_down();
    sched_release.wait();
    record("scheduler_exit");
    return FakeAction::Proceed;
  });

  std::latch reap_entered(1);
  std::latch reap_release(1);
  std::atomic<bool> reap2_ran{false};
  std::mutex reap2_mu;
  std::condition_variable reap2_cv;
  auto reap_store = pools.schedule();
  reap_store->faults.set_hook(FakeOp::RemoveIfVersion, [&](std::size_t, const FakeCall& call) {
    if (call.oid == "1..r.0.0") {
      reap_entered.count_down();
      reap_release.wait();
      record("reaper_item1");
    } else if (call.oid == "1..r.0.1") {
      {
        const std::scoped_lock lock(reap2_mu);
        reap2_ran = true;
      }
      record("reaper_item2");
      reap2_cv.notify_all();
    }
    return FakeAction::Proceed;
  });
  std::vector<std::unique_ptr<ScheduleStore>> reap_stores;
  reap_stores.push_back(std::move(reap_store));

  auto ctl = pools.control();
  ASSERT_TRUE(ctl->create({"", "b1"}, {"b1", 0, 1, "ACTIVE", 1, {}}));
  seed_state(pools, ".b1.0.0", "t1", {1, 2.0, 1, 3, 4, false, {}});
  seed_state(pools, ".b1.0.0", "t2", {1, 2.0, 1, 3, 4, false, {}});
  pools.set(FakePool::State, ".b1.0.0", "d1", "bad");

  std::latch lane_entered(1);
  std::latch lane_release(1);
  FakeTransition client;
  client.move = [&](const TransitionRequest& req, const std::stop_token&) {
    if (req.object.storage_key == "t1") {
      lane_entered.count_down();
      lane_release.wait();
      record("lane_t1");
    } else {
      record("lane_t2");
    }
    return TransitionResponse{TransitionOutcome::kCompleted, 0, {}, 0, req.job_id, {}};
  };

  Metrics metrics;
  InflightSet inflight;
  ControlCache controls;
  PendingCache pending;
  Backoff backoff{1ms, 2ms, [] { return 0.0; }};
  Breaker breaker(0, backoff, clock, metrics);
  Holdoff holdoff(0, backoff, clock, metrics);
  DropLogLimiter drop_log(3600000, 0, metrics);
  SafeBuffer buf;
  std::ostream out(&buf);
  Logger logger(out);
  WorkerShared shared{cfg,      60,       {1},     clock,   client,  metrics,
                      inflight, controls, pending, breaker, holdoff, {}};

  std::latch worker_entered(1);
  std::latch worker_release(1);
  auto make_worker_res = [&]() -> WorkerResources {
    auto state = pools.state();
    state->faults.set_hook(FakeOp::Read, [&](std::size_t, const FakeCall& call) {
      if (call.key == "d1") {
        worker_entered.count_down();
        worker_release.wait();
        record("worker_d1");
      }
      return FakeAction::Proceed;
    });
    return {std::move(state), pools.counter(), pools.schedule(), pools.control(),
            [id = 0ULL]() mutable { return ++id; }};
  };

  TransitionLane lane(shared, [&]() -> WorkerResources {
    return {pools.state(), pools.counter(), pools.schedule(), pools.control(),
            [id = 0ULL]() mutable { return ++id; }};
  });
  Worker worker(shared, make_worker_res());
  JobQueue queue(10);
  ASSERT_EQ(queue.push(must_reserve(inflight, {3, {"", "b1"}, 0, 0, "t1"})), PushStatus::kAccepted);
  ASSERT_EQ(queue.push(must_reserve(inflight, {3, {"", "b1"}, 0, 0, "d1"})), PushStatus::kAccepted);
  ASSERT_EQ(queue.push(must_reserve(inflight, {3, {"", "b1"}, 0, 0, "t2"})), PushStatus::kAccepted);

  Reaper reaper({.stores = std::move(reap_stores),
                 .capacity = 4,
                 .metrics = &metrics,
                 .logger = &logger,
                 .clock = &clock});
  ASSERT_EQ(reaper.enqueue("1..r.0.0", 1), ReapStatus::kAccepted);
  ASSERT_EQ(reaper.enqueue("1..r.0.1", 1), ReapStatus::kAccepted);
  Scheduler sched({.config = cfg,
                   .day_seconds = 60,
                   .clock = clock,
                   .store = std::move(sched_store),
                   .queue = queue,
                   .inflight = inflight,
                   .metrics = &metrics});

  std::stop_source stop;
  std::latch run_done(1);
  std::jthread runner([&] {
    const auto res = run({.config = cfg,
                          .clock = clock,
                          .scheduler = sched,
                          .reaper = &reaper,
                          .workers = {&worker},
                          .lane = &lane,
                          .queue = queue,
                          .inflight = inflight,
                          .worker_shared = shared,
                          .metrics = &metrics,
                          .logger = &logger,
                          .drop_log = &drop_log},
                         stop.get_token());
    EXPECT_TRUE(res.has_value());
    record("run_returned");
    run_done.count_down();
  });

  sched_entered.wait();
  reap_entered.wait();
  lane_entered.wait();
  worker_entered.wait();

  stop.request_stop();
  // Give run() time to react if it stopped the reaper before the scheduler.
  std::this_thread::sleep_for(30ms);
  reap_release.count_down();
  {
    std::unique_lock lock(reap2_mu);
    reap2_cv.wait_for(lock, 5s, [&] { return reap2_ran.load(); });
  }
  EXPECT_TRUE(reap2_ran.load());

  sched_release.count_down();
  // Give run() time to close the queue (and, if mutated, wrongly close the lane before workers
  // end).
  std::this_thread::sleep_for(30ms);
  worker_release.count_down();
  while (true) {
    {
      const std::scoped_lock lock(order_mu);
      if (order.size() >= 4) {
        break;
      }
    }
    std::this_thread::yield();
  }
  lane_release.count_down();
  run_done.wait();

  const std::vector<std::string> expected{"reaper_item1", "reaper_item2", "scheduler_exit",
                                          "worker_d1",    "lane_t1",      "lane_t2",
                                          "run_returned"};
  EXPECT_EQ(order, expected);
  EXPECT_EQ(metrics.result_committed.load(), 2U);

  const auto lines = buf.parse_lines();
  ASSERT_FALSE(lines.empty());
  EXPECT_EQ(lines.back()["event"], "drop_summary");
  EXPECT_EQ(lines.back()["suppressed"], 1);
}

TEST(Lifecycle, OnceReturnsDistinctStatusWithSummary) {
  ControlledClock clock{WallTime(150s)};
  FakePools pools;
  Config cfg = base_config();
  auto ctl = pools.control();
  ASSERT_TRUE(ctl->create({"", "b1"}, {"b1", 0, 1, "ACTIVE", 1, {}}));
  pools.set(FakePool::Schedule, "1..b1.0.0", "k1", "1");

  FakeTransition client;
  auto run_case = [&](bool fail_list, bool request_stop) {
    Metrics metrics;
    InflightSet inflight;
    ControlCache controls;
    PendingCache pending;
    Backoff backoff{1ms, 2ms, [] { return 0.0; }};
    Breaker breaker(0, backoff, clock, metrics);
    Holdoff holdoff(0, backoff, clock, metrics);
    WorkerShared shared{cfg,      60,       {1},     clock,   client,  metrics,
                        inflight, controls, pending, breaker, holdoff, {}};
    Worker worker(shared, {pools.state(), pools.counter(), pools.schedule(), pools.control(),
                           [id = 0ULL]() mutable { return ++id; }});
    auto store = pools.schedule();
    if (fail_list) {
      store->faults.set_hook(FakeOp::List, [](std::size_t, const FakeCall&) -> Result<FakeAction> {
        return fail(ErrorKind::kTransient, "list boom");
      });
    }
    JobQueue queue(10);
    Scheduler sched({.config = cfg,
                     .day_seconds = 60,
                     .clock = clock,
                     .store = std::move(store),
                     .queue = queue,
                     .inflight = inflight,
                     .metrics = &metrics});
    std::stop_source stop;
    if (request_stop) {
      stop.request_stop();
    }
    return once({.config = cfg,
                 .clock = clock,
                 .scheduler = sched,
                 .workers = {&worker},
                 .queue = queue,
                 .inflight = inflight,
                 .worker_shared = shared,
                 .metrics = &metrics},
                {.closed_day = 1}, stop.get_token());
  };

  const auto ok = run_case(false, false);
  const auto stopped = run_case(false, true);
  const auto err = run_case(true, false);

  EXPECT_EQ(ok.status, OnceStatus::kOk);
  EXPECT_FALSE(ok.error.has_value());
  EXPECT_EQ(ok.summary.jobs, 1U);

  EXPECT_EQ(stopped.status, OnceStatus::kStopped);
  if (stopped.error.has_value()) {
    EXPECT_EQ(stopped.error->kind, ErrorKind::kCancelled);
  } else {
    ADD_FAILURE() << "expected stopped error";
  }
  EXPECT_EQ(stopped.summary.jobs, 0U);

  EXPECT_EQ(err.status, OnceStatus::kPassError);
  if (err.error.has_value()) {
    EXPECT_EQ(err.error->kind, ErrorKind::kTransient);
  } else {
    ADD_FAILURE() << "expected pass error";
  }
  EXPECT_EQ(err.summary.jobs, 0U);
}

// Requests a stop on the first write, which is after the scheduler has seen and logged its error.
class StopOnWrite final : public std::streambuf {
 public:
  explicit StopOnWrite(std::stop_source& stop) : stop_(stop) {}

 protected:
  int_type overflow(int_type ch) override {
    stop_.request_stop();
    return traits_type::not_eof(ch);
  }
  std::streamsize xsputn(const char* /*text*/, std::streamsize count) override {
    stop_.request_stop();
    return count;
  }

 private:
  std::stop_source& stop_;
};

TEST(Lifecycle, OnceReportsStopWhenItFollowsAPassError) {
  ControlledClock clock{WallTime(150s)};
  FakePools pools;
  const Config cfg = base_config();
  Metrics metrics;
  InflightSet inflight;
  SharedFixture wiring(cfg, clock, metrics, inflight);
  std::stop_source stop;
  StopOnWrite buf(stop);
  std::ostream out(&buf);
  Logger logger(out);
  auto store = pools.schedule();
  store->faults.set_hook(FakeOp::List, [](std::size_t, const FakeCall&) -> Result<FakeAction> {
    return fail(ErrorKind::kTransient, "list boom");
  });
  JobQueue queue(1);
  Scheduler sched({.config = cfg,
                   .day_seconds = 60,
                   .clock = clock,
                   .store = std::move(store),
                   .queue = queue,
                   .inflight = inflight,
                   .metrics = &metrics,
                   .logger = &logger});

  const auto res = once({.config = cfg,
                         .clock = clock,
                         .scheduler = sched,
                         .queue = queue,
                         .inflight = inflight,
                         .worker_shared = wiring.shared,
                         .metrics = &metrics},
                        {.closed_day = 1}, stop.get_token());

  EXPECT_EQ(res.status, OnceStatus::kStopped);
  EXPECT_EQ(res.error.value_or(Error{}).kind, ErrorKind::kTransient);
}

TEST(Lifecycle, NullWorkerFailsWithoutWaitingForLane) {
  ControlledClock clock{WallTime(150s)};
  FakePools pools;
  const Config cfg = base_config();
  Metrics metrics;
  InflightSet inflight;
  SharedFixture wiring(cfg, clock, metrics, inflight);
  auto resources = [&]() -> WorkerResources {
    return {pools.state(), pools.counter(), pools.schedule(), pools.control(), [] { return 1ULL; }};
  };
  auto deps_failure = [&](auto start) {
    TransitionLane lane(wiring.shared, resources);
    JobQueue queue(1);
    Scheduler sched({.config = cfg,
                     .day_seconds = 60,
                     .clock = clock,
                     .store = pools.schedule(),
                     .queue = queue,
                     .inflight = inflight,
                     .metrics = &metrics});
    const LifecycleDeps deps{.config = cfg,
                             .clock = clock,
                             .scheduler = sched,
                             .workers = {nullptr},
                             .lane = &lane,
                             .queue = queue,
                             .inflight = inflight,
                             .worker_shared = wiring.shared,
                             .metrics = &metrics};
    return start(deps);
  };

  const auto run_error = deps_failure([](const LifecycleDeps& deps) {
    const auto res = run(deps, {});
    return res ? Error{} : res.error();
  });
  const auto once_result =
      deps_failure([](const LifecycleDeps& deps) { return once(deps, {.closed_day = 1}, {}); });

  EXPECT_EQ(run_error.message, "worker pointer cannot be null");
  EXPECT_EQ(once_result.status, OnceStatus::kPassError);
}

TEST(ThreadGroup, FailedStartWakesIdleWaiter) {
  ControlledClock clock{WallTime(0s)};
  ThreadGroup group;
  std::promise<bool> idle;
  auto result = idle.get_future();
  std::jthread waiter;
  auto starter = [&](const std::function<void(std::stop_token)>&) -> std::jthread {
    waiter = std::jthread([&] { idle.set_value(group.wait_until(clock, SteadyTime(1s))); });
    while (clock.waiter_count() == 0) {
      std::this_thread::yield();
    }
    throw std::runtime_error("spawn failed");
  };
  EXPECT_THROW(group.start(starter, [](const std::stop_token&) {}), std::runtime_error);
  EXPECT_EQ(result.wait_for(5s), std::future_status::ready);
  clock.advance(1s);
  EXPECT_TRUE(result.get());
}

TEST(Lifecycle, ThreadStartFailureAtEveryPositionLeavesNothingRunning) {
  ControlledClock clock{WallTime(200s)};
  FakePools pools;
  Config cfg = base_config();
  cfg.metrics_interval_ms = 1000;

  for (int fail_at = 1; fail_at <= 5; ++fail_at) {
    Metrics metrics;
    InflightSet inflight;
    FakeTransition client;
    ControlCache controls;
    PendingCache pending;
    Backoff backoff{1ms, 2ms, [] { return 0.0; }};
    Breaker breaker(0, backoff, clock, metrics);
    Holdoff holdoff(0, backoff, clock, metrics);
    DropLogLimiter drop_log(1000, 1, metrics);
    SafeBuffer buf;
    std::ostream out(&buf);
    Logger logger(out);
    WorkerShared shared{cfg,      60,       {1},     clock,   client,  metrics,
                        inflight, controls, pending, breaker, holdoff, {}};
    Worker worker(shared, {pools.state(), pools.counter(), pools.schedule(), pools.control(),
                           [id = 0ULL]() mutable { return ++id; }});
    JobQueue queue(10);
    Scheduler sched({.config = cfg,
                     .day_seconds = 60,
                     .clock = clock,
                     .store = pools.schedule(),
                     .queue = queue,
                     .inflight = inflight,
                     .metrics = &metrics});

    std::vector<std::unique_ptr<ScheduleStore>> stores;
    stores.push_back(pools.schedule());
    std::atomic<int> calls{0};
    if (fail_at == 5) {
      for (const char* key : {"a", "b"}) {
        ASSERT_EQ(queue.push(must_reserve(inflight, {1, {"", "missing"}, 0, 0, key})),
                  PushStatus::kAccepted);
      }
    }
    auto starter = [&](std::function<void(std::stop_token)> fn) -> std::jthread {
      if (++calls == fail_at) {
        if (fail_at == 5) {
          while (metrics.jobs_done.load() < 2) {
            std::this_thread::yield();
          }
        }
        throw std::runtime_error("spawn failed");
      }
      return std::jthread(std::move(fn));
    };
    Reaper reaper({.stores = std::move(stores),
                   .capacity = 4,
                   .metrics = &metrics,
                   .thread_starter = starter});

    std::stop_source stop;
    const auto res = run({.config = cfg,
                          .clock = clock,
                          .scheduler = sched,
                          .reaper = &reaper,
                          .workers = {&worker},
                          .queue = queue,
                          .inflight = inflight,
                          .worker_shared = shared,
                          .metrics = &metrics,
                          .logger = &logger,
                          .drop_log = &drop_log,
                          .thread_starter = starter},
                         stop.get_token());
    ASSERT_FALSE(res.has_value()) << "fail_at=" << fail_at;
    EXPECT_EQ(calls.load(), fail_at);
    if (fail_at == 5) {
      const auto lines = buf.parse_lines();
      ASSERT_EQ(lines.size(), 2U);
      EXPECT_EQ(lines.back()["event"], "drop_summary");
      EXPECT_EQ(lines.back()["suppressed"], 1);
    }
    EXPECT_EQ(clock.waiter_count(), 0U);
  }
}

TEST(Lifecycle, ZeroIntervalsSpawnNoTimerThreads) {
  ControlledClock clock{WallTime(200s)};
  FakePools pools;
  Config cfg = base_config();
  cfg.metrics_interval_ms = 0;

  Metrics metrics;
  InflightSet inflight;
  DropLogLimiter drop_log(0, 1, metrics);
  SafeBuffer buf;
  std::ostream out(&buf);
  Logger logger(out);
  JobQueue queue(4);
  Scheduler sched({.config = cfg,
                   .day_seconds = 60,
                   .clock = clock,
                   .store = pools.schedule(),
                   .queue = queue,
                   .inflight = inflight,
                   .metrics = &metrics});

  std::atomic<int> spawns{0};
  std::stop_source stop;
  SharedFixture wiring(cfg, clock, metrics, inflight);
  std::jthread runner([&] {
    const auto res = run({.config = cfg,
                          .clock = clock,
                          .scheduler = sched,
                          .queue = queue,
                          .inflight = inflight,
                          .worker_shared = wiring.shared,
                          .metrics = &metrics,
                          .logger = &logger,
                          .drop_log = &drop_log,
                          .thread_starter =
                              [&](std::function<void(std::stop_token)> fn) {
                                ++spawns;
                                return std::jthread(std::move(fn));
                              }},
                         stop.get_token());
    EXPECT_TRUE(res.has_value());
  });

  while (clock.waiter_count() == 0) {
    std::this_thread::yield();
  }
  stop.request_stop();
  runner.join();
  EXPECT_EQ(spawns.load(), 1);  // Only the scheduler thread.
}

TEST(Lifecycle, StressDropsAndRandomStopsUnderTsan) {
  for (std::uint64_t seed : {1ULL, 2ULL, 3ULL}) {
    std::mt19937_64 rng(seed);
    SystemClock clock;
    FakePools pools;
    Config cfg = base_config();
    cfg.shutdown_grace_ms = 20;
    cfg.transition_lane_size = 1;
    cfg.transition_lane_capacity = 4;
    cfg.metrics_interval_ms = 0;

    auto ctl = pools.control();
    ASSERT_TRUE(ctl->create({"", "b1"}, {"b1", 0, 1, "ACTIVE", 1, {}}));
    for (int i = 0; i < 40; ++i) {
      const std::string key = "k" + std::to_string(i);
      if (i % 3 == 0) {
        pools.set(FakePool::State, ".b1.0.0", key, "bad");
      } else {
        seed_state(pools, ".b1.0.0", key, {1, 2.0, 1, 3, 4, false, {}});
      }
      pools.set(FakePool::Schedule, "1..b1.0.0", key, "1");
    }

    FakeTransition client;
    client.move = [&](const TransitionRequest& req,
                      const std::stop_token& stop) -> Result<TransitionResponse> {
      if (stop.stop_requested()) {
        return fail(ErrorKind::kCancelled, "stopped");
      }
      return TransitionResponse{TransitionOutcome::kCompleted, 0, {}, 0, req.job_id, {}};
    };

    Metrics metrics;
    InflightSet inflight;
    ControlCache controls;
    PendingCache pending;
    Backoff backoff{1ms, 2ms, [] { return 0.0; }};
    Breaker breaker(0, backoff, clock, metrics);
    Holdoff holdoff(0, backoff, clock, metrics);
    DropLogLimiter drop_log(50, 2, metrics);
    SafeBuffer buf;
    std::ostream out(&buf);
    Logger logger(out);
    WorkerShared shared{cfg,      60,       {1},     clock,   client,  metrics,
                        inflight, controls, pending, breaker, holdoff, {}};
    auto make_res = [&]() -> WorkerResources {
      return {pools.state(), pools.counter(), pools.schedule(), pools.control(),
              [id = 0ULL]() mutable { return ++id; }};
    };
    TransitionLane lane(shared, make_res);
    Worker w0(shared, make_res());
    Worker w1(shared, make_res());
    JobQueue queue(16);
    Scheduler sched({.config = cfg,
                     .day_seconds = 60,
                     .clock = clock,
                     .store = pools.schedule(),
                     .queue = queue,
                     .inflight = inflight,
                     .metrics = &metrics});

    std::stop_source stop;
    std::jthread runner([&] {
      const auto res = run({.config = cfg,
                            .clock = clock,
                            .scheduler = sched,
                            .workers = {&w0, &w1},
                            .lane = &lane,
                            .queue = queue,
                            .inflight = inflight,
                            .worker_shared = shared,
                            .metrics = &metrics,
                            .logger = &logger,
                            .drop_log = &drop_log},
                           stop.get_token());
      EXPECT_TRUE(res.has_value());
    });

    while (metrics.jobs_pushed.load() == 0 || metrics.jobs_done.load() == 0) {
      std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(rng() % 20));
    stop.request_stop();
    runner.join();

    std::uint64_t accounted = 0;
    for (const auto& entry : buf.parse_lines()) {
      if (entry["event"] == "job") {
        ++accounted;
      } else if (entry["event"] == "drop_summary") {
        accounted += entry["suppressed"].get<std::uint64_t>();
      }
    }
    EXPECT_EQ(accounted, metrics.jobs_done.load());
  }
}

}  // namespace
}  // namespace tiering::agent::lifecycle_test
