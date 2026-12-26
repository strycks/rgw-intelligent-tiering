// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/clock.h"

#include <gtest/gtest.h>

#include <chrono>
#include <condition_variable>
#include <latch>
#include <mutex>
#include <stop_token>
#include <thread>
#include <utility>

#include "tiering/fake_clock.h"

namespace tiering {
namespace {

using namespace std::chrono_literals;

constexpr WallTime kStart{1'700'000'000s};

TEST(FakeClock, SleepAdvancesBothClocksWithoutWaiting) {
  FakeClock clock(kStart);
  const SteadyTime steady_start = clock.steady_now();

  EXPECT_TRUE(clock.sleep_for(1h, {}));

  EXPECT_EQ(clock.now(), kStart + 1h);
  EXPECT_EQ(clock.steady_now(), steady_start + 1h);
}

TEST(FakeClock, SleepAfterStopDoesNotAdvance) {
  FakeClock clock(kStart);
  std::stop_source stop;
  stop.request_stop();

  EXPECT_FALSE(clock.sleep_for(1h, stop.get_token()));

  EXPECT_EQ(clock.now(), kStart);
}

TEST(FakeClock, WallClockCanStepBackWithoutMovingSteadyClock) {
  FakeClock clock(kStart);
  const SteadyTime steady_start = clock.steady_now();

  clock.set_wall(kStart - 1h);

  EXPECT_EQ(clock.now(), kStart - 1h);
  EXPECT_EQ(clock.steady_now(), steady_start);
}

TEST(SystemClock, SleepWaitsForTheDuration) {
  SystemClock clock;
  const SteadyTime start = clock.steady_now();

  EXPECT_TRUE(clock.sleep_for(20ms, {}));

  EXPECT_GE(clock.steady_now() - start, 20ms);
}

TEST(SystemClock, StopEndsASleepEarly) {
  SystemClock clock;
  bool completed = true;
  const SteadyTime start = clock.steady_now();
  {
    std::jthread sleeper(
        [&](std::stop_token stop) { completed = clock.sleep_for(1h, std::move(stop)); });
    sleeper.request_stop();
  }

  EXPECT_FALSE(completed);
  EXPECT_LT(clock.steady_now() - start, 1min);
}

TEST(FakeClock, WaitUntilReturnsFalseWhenClockAdvancesPastDeadline) {
  FakeClock clock(kStart);
  const SteadyTime deadline = clock.steady_now() + 1h;
  std::mutex mutex;
  std::condition_variable_any changed;
  std::latch started(1);
  bool ready_result = true;
  {
    std::jthread waiter([&](std::stop_token stop) {
      std::unique_lock lock(mutex);
      started.count_down();
      ready_result =
          clock.wait_until(lock, changed, deadline, std::move(stop), [] { return false; });
    });
    started.wait();
    clock.advance(1h);
    waiter.join();
  }
  EXPECT_FALSE(ready_result);
}

TEST(FakeClock, WaitUntilWakesImmediatelyWhenConditionBecomesReady) {
  FakeClock clock(kStart);
  const SteadyTime deadline = clock.steady_now() + 1h;
  std::mutex mutex;
  std::condition_variable_any changed;
  bool flag = false;
  std::latch started(1);
  bool ready_result = false;
  {
    std::jthread waiter([&](std::stop_token stop) {
      std::unique_lock lock(mutex);
      started.count_down();
      ready_result =
          clock.wait_until(lock, changed, deadline, std::move(stop), [&] { return flag; });
    });
    started.wait();
    {
      const std::scoped_lock lock(mutex);
      flag = true;
    }
    changed.notify_all();
    waiter.join();
  }
  EXPECT_TRUE(ready_result);
}

TEST(SystemClock, WaitUntilReturnsFalseOnTimeoutAndTrueWhenReady) {
  SystemClock clock;
  std::mutex mutex;
  std::condition_variable_any changed;
  std::unique_lock lock(mutex);
  EXPECT_FALSE(
      clock.wait_until(lock, changed, clock.steady_now() + 10ms, {}, [] { return false; }));
  EXPECT_TRUE(clock.wait_until(lock, changed, clock.steady_now() + 1h, {}, [] { return true; }));
}

TEST(Clock, DeadlineAfterSaturatesWithoutOverflow) {
  const SteadyTime base = SteadyTime::max() - 10ms;
  EXPECT_EQ(deadline_after(base, 5ms), SteadyTime::max() - 5ms);
  EXPECT_EQ(deadline_after(base, 10ms), SteadyTime::max());
  EXPECT_EQ(deadline_after(base, 1h), SteadyTime::max());
  EXPECT_EQ(deadline_after(base, std::chrono::nanoseconds::max()), SteadyTime::max());
  EXPECT_EQ(deadline_after(base, 0ns), base);
  EXPECT_EQ(deadline_after(base, -5ms), base);
}

}  // namespace
}  // namespace tiering
