// SPDX-License-Identifier: LGPL-2.1-or-later
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <latch>
#include <memory>
#include <sstream>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include "scheduler_env.h"
#include "tiering/agent/config.h"
#include "tiering/agent/dispatch.h"
#include "tiering/agent/job.h"
#include "tiering/agent/metrics.h"
#include "tiering/agent/scheduler.h"
#include "tiering/bounded_queue.h"
#include "tiering/error.h"
#include "tiering/fake_clock.h"
#include "tiering/fake_pools.h"

namespace tiering::agent {
namespace {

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
