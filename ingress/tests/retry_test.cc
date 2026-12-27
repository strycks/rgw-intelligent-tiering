// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/ingress/retry.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <limits>
#include <random>
#include <stop_token>

#include "tiering/clock.h"
#include "tiering/fake_clock.h"

namespace tiering::ingress {
namespace {

using namespace std::chrono_literals;

constexpr WallTime kStart{1'700'000'000s};

RandomSource make_rng(std::uint64_t seed) {
  return [prng = std::mt19937_64(seed)](std::int64_t inclusive_max) mutable {
    std::uniform_int_distribution<std::int64_t> dist(0, inclusive_max);
    return dist(prng);
  };
}

TEST(RetryBudget, StopsAfterMaxAttempts) {
  FakeClock clock(kStart);
  RetryBudget budget(clock, 3, 5s, 10ms, 100ms);
  EXPECT_TRUE(budget.can_attempt());

  budget.record_attempt();
  EXPECT_EQ(budget.attempts(), 1);
  EXPECT_TRUE(budget.can_attempt());

  budget.record_attempt();
  EXPECT_TRUE(budget.can_attempt());

  budget.record_attempt();
  EXPECT_FALSE(budget.can_attempt());
}

TEST(RetryBudget, StopsWhenElapsedDurationReachesLimit) {
  FakeClock clock(kStart);
  RetryBudget budget(clock, 10, 20ms, 10ms, 100ms);
  EXPECT_TRUE(budget.can_attempt());
  EXPECT_EQ(budget.remaining(), 20ms);

  clock.advance(20ms);
  EXPECT_FALSE(budget.can_attempt());
  EXPECT_EQ(budget.elapsed(), 20ms);
  EXPECT_EQ(budget.remaining(), 0ns);

  clock.advance(10ms);
  EXPECT_EQ(budget.remaining(), 0ns);
}

TEST(RetryBudget, SleepReturnsFalseWhenExhausted) {
  FakeClock clock(kStart);
  RetryBudget budget(clock, 1, 1s, 10ms, 100ms);
  budget.record_attempt();

  EXPECT_FALSE(budget.sleep({}, make_rng(1)));
  EXPECT_EQ(clock.steady_now(), SteadyTime{});
}

TEST(RetryBudget, SleepReturnsFalseWhenStopRequested) {
  FakeClock clock(kStart);
  RetryBudget budget(clock, 5, 5s, 500ms, 1s);
  budget.record_attempt();

  std::stop_source stop;
  stop.request_stop();
  EXPECT_FALSE(budget.sleep(stop.get_token(), make_rng(1)));
  EXPECT_EQ(clock.steady_now(), SteadyTime{});
}

TEST(RetryBudget, DoublingCapsWithoutOverflow) {
  FakeClock clock(kStart);
  RetryBudget budget(clock, 100, 1h, 1s, 5s);
  for (int i = 0; i < 60; ++i) {
    budget.record_attempt();
  }

  const auto delay = budget.next_delay(make_rng(42));
  EXPECT_GE(delay, 0ns);
  EXPECT_LE(delay, 5s);
  EXPECT_TRUE(budget.sleep({}, make_rng(42)));
  EXPECT_GT(clock.steady_now(), SteadyTime{});
}

TEST(RetryBudget, JitterStaysWithinBoundsWithoutOverflow) {
  constexpr auto kMaxNs = std::chrono::nanoseconds(std::numeric_limits<std::int64_t>::max());

  const struct {
    const char* name;
    std::chrono::nanoseconds base;
    std::chrono::nanoseconds max_backoff;
    std::chrono::nanoseconds remaining;
    bool null_rng;
  } cases[] = {
      {"ordinary_100ms", 100ms, 500ms, 10s, false},
      {"base_4e18_ns", 4'000'000'000'000'000'000ns, kMaxNs, kMaxNs, false},
      {"base_near_max", kMaxNs - 1000ns, kMaxNs, kMaxNs, false},
      {"null_rng_deterministic", 100ms, 500ms, 10s, true},
      {"remaining_very_small", 100ms, 500ms, 5ms, false},
  };

  for (const auto& tc : cases) {
    SCOPED_TRACE(tc.name);
    FakeClock clock(kStart);
    RetryBudget budget(clock, 10, tc.remaining, tc.base, tc.max_backoff);
    budget.record_attempt();

    for (std::uint64_t seed = 1; seed <= 10; ++seed) {
      const auto delay = tc.null_rng ? budget.next_delay() : budget.next_delay(make_rng(seed));
      EXPECT_GE(delay, 0ns);
      EXPECT_LE(delay, tc.max_backoff);
      EXPECT_LE(delay, tc.remaining);
      if (tc.null_rng) {
        EXPECT_EQ(delay, 80ms);
      }
    }
  }
}

TEST(SaturatingAdd, ClampsAtUint64Max) {
  constexpr std::uint64_t kMax = std::numeric_limits<std::uint64_t>::max();
  EXPECT_EQ(saturating_add(0, 0), 0U);
  EXPECT_EQ(saturating_add(10, 20), 30U);
  EXPECT_EQ(saturating_add(kMax, 0), kMax);
  EXPECT_EQ(saturating_add(kMax, 1), kMax);
  EXPECT_EQ(saturating_add(kMax - 10, 11), kMax);
  EXPECT_EQ(saturating_add(kMax - 10, 5), kMax - 5);
}

}  // namespace
}  // namespace tiering::ingress
