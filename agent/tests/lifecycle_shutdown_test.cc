// SPDX-License-Identifier: LGPL-2.1-or-later
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <ios>
#include <latch>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <ostream>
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
#include "tiering/agent/worker.h"
#include "tiering/bounded_queue.h"
#include "tiering/clock.h"
#include "tiering/error.h"
#include "tiering/fake_pools.h"
#include "tiering/store.h"
#include "tiering/transition.h"

namespace tiering::agent {

struct ReaperTestPeer {
  static std::stop_token stop_token(const Reaper& reaper) {
    return reaper.stop_source_.get_token();
  }
};

}  // namespace tiering::agent

namespace tiering::agent::lifecycle_test {
namespace {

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

}  // namespace
}  // namespace tiering::agent::lifecycle_test
