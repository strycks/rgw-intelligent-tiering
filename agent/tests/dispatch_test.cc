// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/agent/dispatch.h"

#include <gtest/gtest.h>

#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <stop_token>
#include <thread>
#include <vector>

#include "tiering/agent/metrics.h"
#include "tiering/clock.h"
#include "tiering/fake_clock.h"

namespace tiering::agent {
namespace {
using namespace std::chrono_literals;

Backoff policy(double jitter = 1) {
  return {1s, 4s, [jitter] { return jitter; }};
}

// Simulate cancellation either during a sleep or just as it completes.
struct InterruptClock final : Clock {
  FakeClock clock{WallTime{}};
  std::stop_source source;
  bool finish = false;

  WallTime now() const override { return clock.now(); }

  SteadyTime steady_now() const override { return clock.steady_now(); }

  bool sleep_for(std::chrono::nanoseconds delay, std::stop_token stop) override {
    if (finish) {
      clock.advance(delay);
    }
    source.request_stop();
    return finish || !stop.stop_requested();
  }

  bool wait_until(std::unique_lock<std::mutex>& lock, std::condition_variable_any& cv,
                  SteadyTime deadline, std::stop_token stop,
                  const std::function<bool()>& ready) override {
    return clock.wait_until(lock, cv, deadline, stop, ready);
  }
};

TEST(Limiter, AllowsBurstThenRefills) {
  FakeClock clock({});
  Limiter limiter(10, clock);
  for (int i = 0; i < 10; ++i) {
    EXPECT_FALSE(limiter.wait().slept);
  }
  EXPECT_TRUE(limiter.wait().slept);
  EXPECT_EQ(clock.steady_now(), SteadyTime(100ms));
}

TEST(Limiter, CancellationPreservesTokens) {
  for (bool finish : {false, true}) {
    InterruptClock clock;
    clock.finish = finish;
    Limiter limiter(10, clock);
    std::stop_source cancelled;
    cancelled.request_stop();
    Limiter disabled(0, clock);
    EXPECT_FALSE(disabled.wait(cancelled.get_token()).stopped);
    auto result = limiter.wait(cancelled.get_token());
    EXPECT_TRUE(result.stopped);
    EXPECT_FALSE(result.slept);
    for (int i = 0; i < 10; ++i) {
      EXPECT_FALSE(limiter.wait().slept);
    }
    result = limiter.wait(clock.source.get_token());
    EXPECT_TRUE(result.slept);
    EXPECT_TRUE(result.stopped);
    if (!finish) {
      clock.clock.advance(100ms);
    }
    EXPECT_FALSE(limiter.wait().slept);
  }
}

TEST(Breaker, CountsConsecutiveFailuresWithJitter) {
  for (int jitter : {0, 1}) {
    FakeClock clock({});
    Metrics metrics;
    Breaker b(3, policy(jitter), clock, metrics);
    b.record_failure();
    b.record_failure();
    b.record_success();
    b.record_failure();
    b.record_failure();
    EXPECT_FALSE(b.is_open());
    b.record_failure();
    EXPECT_TRUE(b.is_open());
    EXPECT_EQ(metrics.breaker_open.load(), 1);
    EXPECT_EQ(metrics.breaker_opens.load(), 1U);
    clock.advance(jitter == 0 ? 499ms : 999ms);
    EXPECT_TRUE(b.is_open());
    clock.advance(1ms);
    EXPECT_FALSE(b.is_open());
  }
}

TEST(Breaker, DoublesUntilCappedAndResetsAfterProbe) {
  FakeClock clock({});
  Metrics metrics;
  Breaker b(3, policy(), clock, metrics);
  b.record_failure();
  b.record_failure();
  for (auto delay : {1s, 2s, 4s, 4s}) {
    b.record_failure();
    clock.advance(delay - 1ms);
    EXPECT_TRUE(b.is_open());
    clock.advance(1ms);
    EXPECT_FALSE(b.is_open());
    EXPECT_EQ(metrics.breaker_open.load(), 0);
  }
  b.record_success();
  b.record_failure();
  b.record_failure();
  EXPECT_FALSE(b.is_open());
  b.record_failure();
  auto before = clock.steady_now();
  EXPECT_TRUE(b.wait_closed());
  EXPECT_EQ(clock.steady_now() - before, 1s);
}

TEST(Breaker, IgnoresFailuresUntilDispatchProbes) {
  FakeClock clock({});
  Metrics metrics;
  Breaker b(1, policy(), clock, metrics);
  b.record_failure();
  clock.advance(500ms);
  b.record_failure();
  EXPECT_EQ(metrics.breaker_opens.load(), 1U);
  clock.advance(500ms);
  b.record_failure();
  EXPECT_EQ(metrics.breaker_opens.load(), 1U);
  EXPECT_EQ(metrics.breaker_open.load(), 1);
  EXPECT_FALSE(b.is_open());
  EXPECT_EQ(metrics.breaker_open.load(), 0);
  b.record_failure();
  clock.advance(1999ms);
  EXPECT_TRUE(b.is_open());
  clock.advance(1ms);
  EXPECT_FALSE(b.is_open());
  EXPECT_EQ(metrics.breaker_opens.load(), 2U);
  b.record_failure();
  b.record_success();
  EXPECT_FALSE(b.is_open());
  EXPECT_EQ(metrics.breaker_open.load(), 0);
}

TEST(Breaker, WaitStopsOrAdvancesToProbe) {
  InterruptClock clock;
  Metrics metrics;
  Breaker disabled(0, {}, clock, metrics);
  disabled.record_failure();
  disabled.record_success();
  EXPECT_FALSE(disabled.is_open());
  EXPECT_TRUE(disabled.wait_closed());
  Breaker b(1, policy(), clock, metrics);
  EXPECT_TRUE(b.wait_closed());
  EXPECT_EQ(clock.steady_now(), SteadyTime{});
  b.record_failure();
  EXPECT_FALSE(b.wait_closed(clock.source.get_token()));
  EXPECT_TRUE(b.is_open());
}

TEST(Holdoff, DoublesCapsAndClears) {
  FakeClock clock({});
  Metrics metrics;
  Holdoff h(2, policy(), clock, metrics);
  for (auto delay : {1s, 2s, 4s, 4s}) {
    h.fail("a");
    EXPECT_EQ(metrics.holdoff_entries.load(), 1);
    clock.advance(delay - 1ms);
    EXPECT_TRUE(h.blocked("a"));
    clock.advance(1ms);
    EXPECT_FALSE(h.blocked("a"));
  }
  h.fail("a");
  h.clear("a");
  EXPECT_FALSE(h.blocked("a"));
  EXPECT_EQ(metrics.holdoff_entries.load(), 0);
  h.fail("a");
  clock.advance(1s);
  EXPECT_FALSE(h.blocked("a"));
}

TEST(Holdoff, ReclaimsOnlyOldEntriesAtCapacity) {
  FakeClock clock({});
  Metrics metrics;
  Holdoff disabled(0, {}, clock, metrics);
  disabled.fail("a");
  disabled.clear("a");
  EXPECT_FALSE(disabled.blocked("a"));
  EXPECT_EQ(disabled.size(), 0U);
  Holdoff h(2, policy(), clock, metrics);
  h.fail("a");
  h.fail("b");
  h.fail("c");
  EXPECT_FALSE(h.blocked("c"));
  EXPECT_EQ(metrics.holdoff_full.load(), 1U);
  clock.advance(4999ms);
  h.fail("c");
  EXPECT_FALSE(h.blocked("c"));
  clock.advance(1ms);
  h.fail("c");
  EXPECT_TRUE(h.blocked("c"));
  EXPECT_EQ(h.size(), 1U);
  EXPECT_EQ(metrics.holdoff_entries.load(), 1);
}

TEST(Dispatch, SharesGuardsAcrossThreads) {
  FakeClock clock({});
  Metrics metrics;
  Holdoff h(2, policy(), clock, metrics);
  Limiter limiter(10, clock);
  Breaker b(2, policy(), clock, metrics);
  std::vector<std::jthread> threads;
  threads.reserve(8);
  for (int i = 0; i < 8; ++i) {
    threads.emplace_back([&] {
      for (int n = 0; n < 100; ++n) {
        limiter.wait();
        b.record_failure();
        b.is_open();
        h.fail("key");
        h.blocked("key");
        h.clear("key");
        b.record_success();
      }
    });
  }
  threads.clear();
  EXPECT_EQ(h.size(), 0U);
  EXPECT_FALSE(b.is_open());
}
}  // namespace
}  // namespace tiering::agent
