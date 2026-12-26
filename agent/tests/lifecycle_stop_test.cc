// SPDX-License-Identifier: LGPL-2.1-or-later
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <latch>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <ostream>
#include <stop_token>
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

namespace tiering::agent::lifecycle_test {
namespace {

enum class StopPoint {
  kBeforeFirstList,
  kInList,
  kInPageRead,
  kInRemoval,
  kInWorkerStore,
  kInTransition,
  kFullQueue,
  kFullLane,
};

void run_stop_point(StopPoint point) {
  ControlledClock clock{WallTime(300s)};
  FakePools pools;
  Config cfg = base_config();
  cfg.shutdown_grace_ms = 20;
  cfg.transition_lane_size = 1;
  cfg.transition_lane_capacity = 1;

  auto ctl = pools.control();
  ASSERT_TRUE(ctl->create({"", "b1"}, {"b1", 0, 1, "ACTIVE", 1, {}}));
  for (int i = 0; i < 4; ++i) {
    const std::string key = "k" + std::to_string(i);
    seed_state(pools, ".b1.0.0", key, {1, 2.0, 1, 3, 4, false, {}});
    pools.set(FakePool::Schedule, "1..b1.0.0", key, "1");
  }

  std::latch entered(1);
  std::latch release(1);
  auto sched_store = pools.schedule();
  auto reap_store = pools.schedule();
  if (point == StopPoint::kInList) {
    sched_store->faults.set_hook(FakeOp::List, [&](std::size_t, const FakeCall&) {
      entered.count_down();
      release.wait();
      return FakeAction::Proceed;
    });
  } else if (point == StopPoint::kInPageRead) {
    sched_store->faults.set_hook(FakeOp::Page, [&](std::size_t, const FakeCall&) {
      entered.count_down();
      release.wait();
      return FakeAction::Proceed;
    });
  } else if (point == StopPoint::kInRemoval) {
    reap_store->faults.set_hook(FakeOp::RemoveIfVersion, [&](std::size_t, const FakeCall&) {
      entered.count_down();
      release.wait();
      return FakeAction::Proceed;
    });
  }

  FakeTransition client;
  if (point == StopPoint::kInTransition || point == StopPoint::kFullLane) {
    client.move = [&](const TransitionRequest& req, const std::stop_token& stop) {
      if (point == StopPoint::kInTransition) {
        entered.count_down();
      }
      std::mutex m;
      std::condition_variable_any cv;
      std::unique_lock lock(m);
      cv.wait(lock, stop, [] { return false; });
      return stop.stop_requested() ? fail(ErrorKind::kCancelled, "stopped")
                                   : Result<TransitionResponse>(TransitionResponse{
                                         TransitionOutcome::kCompleted, 0, {}, 0, req.job_id, {}});
    };
  }

  Metrics metrics;
  InflightSet inflight;
  ControlCache controls;
  PendingCache pending;
  Backoff backoff{1ms, 2ms, [] { return 0.0; }};
  Breaker breaker(0, backoff, clock, metrics);
  Holdoff holdoff(0, backoff, clock, metrics);
  SafeBuffer buf;
  std::ostream out(&buf);
  Logger logger(out);
  WorkerShared shared{cfg,      60,       {1},     clock,   client,  metrics,
                      inflight, controls, pending, breaker, holdoff, {}};

  auto make_res = [&](bool hook_worker) -> WorkerResources {
    auto state = pools.state();
    if (hook_worker && point == StopPoint::kInWorkerStore) {
      state->faults.set_hook(FakeOp::Read, [&](std::size_t, const FakeCall&) {
        entered.count_down();
        release.wait();
        return FakeAction::Proceed;
      });
    }
    return {std::move(state), pools.counter(), pools.schedule(), pools.control(),
            [id = 0ULL]() mutable { return ++id; }};
  };

  TransitionLane lane(shared, [&] { return make_res(false); });
  Worker worker(shared, make_res(true));
  JobQueue queue(point == StopPoint::kFullQueue ? 1 : 10);

  if (point == StopPoint::kFullQueue) {
    ASSERT_EQ(queue.push(must_reserve(inflight, {1, {"", "b1"}, 0, 0, "k0"})),
              PushStatus::kAccepted);
  }
  if (point == StopPoint::kFullLane) {
    for (const char* key : {"k0", "k1", "k2", "k3"}) {
      ASSERT_EQ(queue.push(must_reserve(inflight, {1, {"", "b1"}, 0, 0, key})),
                PushStatus::kAccepted);
    }
  }

  std::vector<std::unique_ptr<ScheduleStore>> reap_stores;
  reap_stores.push_back(std::move(reap_store));
  Reaper reaper({.stores = std::move(reap_stores), .capacity = 4, .metrics = &metrics});
  if (point == StopPoint::kInRemoval) {
    ASSERT_EQ(reaper.enqueue("1..r.0.0", 1), ReapStatus::kAccepted);
  }

  Scheduler sched({.config = cfg,
                   .day_seconds = 60,
                   .clock = clock,
                   .store = std::move(sched_store),
                   .queue = queue,
                   .inflight = inflight,
                   .metrics = &metrics});

  std::stop_source stop;
  if (point == StopPoint::kBeforeFirstList) {
    stop.request_stop();
  }

  std::latch run_done(1);
  std::jthread runner([&] {
    const auto res = run({.config = cfg,
                          .clock = clock,
                          .scheduler = sched,
                          .reaper = point == StopPoint::kInRemoval ? &reaper : nullptr,
                          .workers = {&worker},
                          .lane = &lane,
                          .queue = queue,
                          .inflight = inflight,
                          .worker_shared = shared,
                          .metrics = &metrics,
                          .logger = &logger},
                         stop.get_token());
    EXPECT_TRUE(res.has_value());
    run_done.count_down();
  });

  if (point == StopPoint::kInList || point == StopPoint::kInPageRead ||
      point == StopPoint::kInRemoval || point == StopPoint::kInWorkerStore ||
      point == StopPoint::kInTransition) {
    entered.wait();
    stop.request_stop();
    if (point != StopPoint::kInTransition) {
      release.count_down();
    }
  } else if (point == StopPoint::kFullQueue) {
    while (queue.size() == 0 && metrics.jobs_done.load() == 0) {
      std::this_thread::yield();
    }
    stop.request_stop();
  } else if (point == StopPoint::kFullLane) {
    while (metrics.transition_lane_active.load() < 1 || metrics.transition_lane_queued.load() < 1) {
      std::this_thread::yield();
    }
    stop.request_stop();
  }

  while (!run_done.try_wait()) {
    clock.advance(20ms);
    std::this_thread::yield();
  }
  run_done.wait();

  std::size_t logged_jobs = 0;
  for (const auto& entry : buf.parse_lines()) {
    if (entry["event"] == "job") {
      ++logged_jobs;
    }
  }
  EXPECT_EQ(logged_jobs, metrics.jobs_done.load());

  if (point == StopPoint::kInTransition || point == StopPoint::kFullLane) {
    // Any object whose transition actually started must keep its pending lease.
    bool saw_pending = false;
    for (int i = 0; i < 4; ++i) {
      if (const auto st = read_state(pools, ".b1.0.0", "k" + std::to_string(i));
          st && st->pending) {
        saw_pending = true;
      }
    }
    EXPECT_TRUE(saw_pending);
  }

  // As in Go, jobs still queued after grace expires get no log line and stay scheduled.
  // Drain them here to release their reservations.
  if (point == StopPoint::kFullLane) {
    EXPECT_GT(queue.size(), 0U);
  }
  while (auto item = queue.pop().item) {
    EXPECT_EQ(pools.get(FakePool::Schedule, "1..b1.0.0", item->job().key), "1");
  }
  EXPECT_EQ(inflight.size(), 0U);
}

TEST(Lifecycle, StopAtEveryPointReleasesReservationsAndKeepsPending) {
  for (const auto point : {StopPoint::kBeforeFirstList, StopPoint::kInList, StopPoint::kInPageRead,
                           StopPoint::kInRemoval, StopPoint::kInWorkerStore,
                           StopPoint::kInTransition, StopPoint::kFullQueue, StopPoint::kFullLane}) {
    run_stop_point(point);
  }
}

TEST(Lifecycle, OnceGraceCountsFromStop) {
  ControlledClock clock{WallTime(300s)};
  FakePools pools;
  Config cfg = base_config();
  cfg.shutdown_grace_ms = 50;

  auto ctl = pools.control();
  ASSERT_TRUE(ctl->create({"", "b1"}, {"b1", 0, 1, "ACTIVE", 1, {}}));
  seed_state(pools, ".b1.0.0", "k1", {1, 2.0, 1, 3, 4, false, {}});
  pools.set(FakePool::Schedule, "1..b1.0.0", "k1", "1");

  std::latch trans_started(1);
  std::atomic<bool> canceled_seen{false};
  FakeTransition client;
  client.move = [&](const TransitionRequest&, const std::stop_token& stop) {
    trans_started.count_down();
    std::mutex m;
    std::condition_variable_any cv;
    std::unique_lock lock(m);
    cv.wait(lock, stop, [] { return false; });
    canceled_seen = stop.stop_requested();
    return fail(ErrorKind::kCancelled, "stopped");
  };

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
  JobQueue queue(10);
  Scheduler sched({.config = cfg,
                   .day_seconds = 60,
                   .clock = clock,
                   .store = pools.schedule(),
                   .queue = queue,
                   .inflight = inflight,
                   .metrics = &metrics});

  std::stop_source stop;
  std::latch done(1);
  OnceResult res;
  std::jthread runner([&] {
    res = once({.config = cfg,
                .clock = clock,
                .scheduler = sched,
                .workers = {&worker},
                .queue = queue,
                .inflight = inflight,
                .worker_shared = shared,
                .metrics = &metrics},
               {.closed_day = 1}, stop.get_token());
    done.count_down();
  });

  trans_started.wait();
  // Advance clock BEFORE stop: grace must NOT have started yet.
  clock.advance(200ms);
  EXPECT_FALSE(done.try_wait());
  EXPECT_FALSE(canceled_seen.load());

  // Now request stop: grace starts from now (200ms + 50ms = 250ms).
  stop.request_stop();
  while (clock.waiter_count() == 0 && !done.try_wait()) {
    std::this_thread::yield();
  }
  clock.advance(49ms);
  EXPECT_FALSE(done.try_wait());

  clock.advance(1ms);
  done.wait();

  EXPECT_EQ(res.status, OnceStatus::kStopped);
  EXPECT_TRUE(canceled_seen.load());
  EXPECT_EQ(res.summary.deferred, 1U);
  EXPECT_EQ(inflight.size(), 0U);
}

TEST(Lifecycle, ConcurrentLoggerWritesWholeLines) {
  SafeBuffer buf;
  std::ostream out(&buf);
  Logger logger(out);
  const WallTime now(1000s);

  std::vector<std::jthread> threads;
  threads.reserve(8);
  for (int t = 0; t < 8; ++t) {
    threads.emplace_back([&, t] {
      for (int i = 0; i < 50; ++i) {
        JobLog log;
        log.key_hex = std::to_string(t * 100 + i);
        log.result = "committed";
        log.path = "recalc";
        ASSERT_TRUE(logger.write(log.line(now)).has_value());
      }
    });
  }
  threads.clear();

  const auto lines = buf.parse_lines();
  EXPECT_EQ(lines.size(), 400U);
  for (const auto& entry : lines) {
    EXPECT_EQ(entry["event"], "job");
    EXPECT_EQ(entry["result"], "committed");
  }
}

}  // namespace
}  // namespace tiering::agent::lifecycle_test
