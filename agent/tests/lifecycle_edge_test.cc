// SPDX-License-Identifier: LGPL-2.1-or-later
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <nlohmann/json.hpp>
#include <ostream>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

#include "lifecycle_env.h"
#include "tiering/agent/config.h"
#include "tiering/agent/control_cache.h"
#include "tiering/agent/dispatch.h"
#include "tiering/agent/job.h"
#include "tiering/agent/lifecycle.h"
#include "tiering/agent/metrics.h"
#include "tiering/agent/pending_cache.h"
#include "tiering/agent/scheduler.h"
#include "tiering/agent/worker.h"
#include "tiering/bounded_queue.h"
#include "tiering/clock.h"
#include "tiering/fake_pools.h"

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

}  // namespace
}  // namespace tiering::agent::lifecycle_test
