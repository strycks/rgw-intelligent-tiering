// SPDX-License-Identifier: LGPL-2.1-or-later
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <nlohmann/json.hpp>
#include <ostream>
#include <random>
#include <stdexcept>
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
