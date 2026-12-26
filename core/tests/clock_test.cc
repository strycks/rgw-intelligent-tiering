// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/clock.h"

#include <gtest/gtest.h>

#include <chrono>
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

}  // namespace
}  // namespace tiering
