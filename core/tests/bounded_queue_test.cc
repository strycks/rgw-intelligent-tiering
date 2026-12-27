// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/bounded_queue.h"

#include <gtest/gtest.h>

#include <chrono>
#include <latch>
#include <memory>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>

#include "tiering/clock.h"
#include "tiering/fake_clock.h"

namespace tiering {
namespace {

using namespace std::chrono_literals;

constexpr WallTime kStart{1'700'000'000s};

struct TrackMove {
  std::string value;
  bool moved_from = false;

  explicit TrackMove(std::string v) : value(std::move(v)) {}

  TrackMove(const TrackMove&) = default;
  TrackMove& operator=(const TrackMove&) = default;

  TrackMove(TrackMove&& other) noexcept : value(std::move(other.value)) { other.moved_from = true; }

  TrackMove& operator=(TrackMove&& other) noexcept {
    if (this != &other) {
      value = std::move(other.value);
      other.moved_from = true;
    }
    return *this;
  }

  ~TrackMove() = default;
};

TEST(BoundedQueue, BlockingPushPreservesRejectedItem) {
  BoundedQueue<TrackMove> queue(1);
  TrackMove item("retained");
  const auto& moved = item.moved_from;
  std::stop_source source;
  source.request_stop();
  EXPECT_EQ(queue.push(std::move(item), source.get_token()), PushStatus::kStopped);
  EXPECT_FALSE(moved);
  ASSERT_EQ(queue.push(TrackMove("first")), PushStatus::kAccepted);
  std::jthread producer([&] { EXPECT_EQ(queue.push(TrackMove("second")), PushStatus::kAccepted); });
  auto first = queue.try_pop();
  if (!first) {
    FAIL() << "expected an item";
  }
  EXPECT_EQ(first->value, "first");
  producer.join();
  queue.close();
  TrackMove closed("closed");
  const auto& closed_moved = closed.moved_from;
  EXPECT_EQ(queue.push(std::move(closed)), PushStatus::kClosed);
  EXPECT_FALSE(closed_moved);
  auto second = queue.pop();
  if (!second.item) {
    FAIL() << "expected an item";
  }
  EXPECT_EQ(second.item->value, "second");
}

TEST(BoundedQueue, RejectsZeroCapacity) {
  EXPECT_THROW((BoundedQueue<int>(0)), std::invalid_argument);
}

TEST(BoundedQueue, TryPushFailsWhenFullAndPreservesItem) {
  BoundedQueue<TrackMove> queue(2);
  TrackMove first("one");
  TrackMove second("two");
  TrackMove third("three");

  EXPECT_TRUE(queue.try_push(std::move(first)));
  EXPECT_TRUE(queue.try_push(std::move(second)));
  EXPECT_EQ(queue.size(), 2U);

  EXPECT_FALSE(queue.try_push(std::move(third)));
  EXPECT_FALSE(third.moved_from);   // NOLINT(bugprone-use-after-move)
  EXPECT_EQ(third.value, "three");  // NOLINT(bugprone-use-after-move)
  EXPECT_EQ(queue.size(), 2U);

  const auto p1 = queue.try_pop();
  ASSERT_TRUE(p1.has_value());
  EXPECT_EQ(p1.value_or(TrackMove("")).value, "one");
  const auto p2 = queue.try_pop();
  ASSERT_TRUE(p2.has_value());
  EXPECT_EQ(p2.value_or(TrackMove("")).value, "two");
  EXPECT_FALSE(queue.try_pop().has_value());
}

TEST(BoundedQueue, CloseRejectsPushesAndLetsReadersDrain) {
  BoundedQueue<int> queue(4);
  ASSERT_TRUE(queue.try_push(10));
  ASSERT_TRUE(queue.try_push(20));

  queue.close();
  EXPECT_TRUE(queue.is_closed());
  EXPECT_FALSE(queue.try_push(30));

  const auto r1 = queue.pop();
  EXPECT_EQ(r1.status, PopStatus::kItem);
  EXPECT_EQ(r1.item, 10);

  const auto r2 = queue.pop();
  EXPECT_EQ(r2.status, PopStatus::kItem);
  EXPECT_EQ(r2.item, 20);

  const auto r3 = queue.pop();
  EXPECT_EQ(r3.status, PopStatus::kClosed);
  EXPECT_FALSE(r3.item.has_value());
}

TEST(BoundedQueue, PopWakesWhenItemIsPushed) {
  BoundedQueue<int> queue(2);
  std::latch started(1);
  PopResult<int> result;
  {
    std::jthread reader([&](const std::stop_token& stop) {
      started.count_down();
      result = queue.pop(stop);
    });
    started.wait();
    ASSERT_TRUE(queue.try_push(42));
    reader.join();
  }
  EXPECT_EQ(result.status, PopStatus::kItem);
  EXPECT_EQ(result.item, 42);
}

TEST(BoundedQueue, PopWakesOnStopRequest) {
  BoundedQueue<int> queue(2);
  std::stop_source stop_source;
  std::latch started(1);
  PopResult<int> result;
  {
    std::jthread reader([&] {
      started.count_down();
      result = queue.pop(stop_source.get_token());
    });
    started.wait();
    stop_source.request_stop();
    reader.join();
  }
  EXPECT_EQ(result.status, PopStatus::kStopped);
  EXPECT_FALSE(result.item.has_value());
}

TEST(BoundedQueue, PopUntilReturnsTimeoutWhenDeadlinePassesOnSystemClock) {
  SystemClock clock;
  BoundedQueue<int> queue(1);
  const auto r1 = queue.pop_until(clock, clock.steady_now() - 1ms);
  EXPECT_EQ(r1.status, PopStatus::kTimeout);
  EXPECT_FALSE(r1.item.has_value());

  const auto start = clock.steady_now();
  const auto r2 = queue.pop_until(clock, start + 15ms);
  EXPECT_EQ(r2.status, PopStatus::kTimeout);
  EXPECT_GE(clock.steady_now() - start, 15ms);
}

TEST(BoundedQueue, PopUntilReturnsTimeoutWhenFakeClockAdvancesPastDeadline) {
  FakeClock clock(kStart);
  const SteadyTime deadline = clock.steady_now() + 1h;
  BoundedQueue<int> queue(1);
  std::latch started(1);
  PopResult<int> result;
  {
    std::jthread reader([&](const std::stop_token& stop) {
      started.count_down();
      result = queue.pop_until(clock, deadline, stop);
    });
    started.wait();
    clock.advance(1h);
    reader.join();
  }
  EXPECT_EQ(result.status, PopStatus::kTimeout);
  EXPECT_FALSE(result.item.has_value());
}

TEST(BoundedQueue, PopUntilPrefersStopOverQueuedItem) {
  SystemClock clock;
  BoundedQueue<int> queue(2);
  ASSERT_TRUE(queue.try_push(7));
  std::stop_source stop_source;
  stop_source.request_stop();

  const auto r = queue.pop_until(clock, clock.steady_now() + 1h, stop_source.get_token());
  EXPECT_EQ(r.status, PopStatus::kStopped);
  EXPECT_FALSE(r.item.has_value());
  EXPECT_EQ(queue.size(), 1U);
}

TEST(BoundedQueue, SupportsMoveOnlyTypes) {
  BoundedQueue<std::unique_ptr<int>> queue(1);
  auto ptr = std::make_unique<int>(99);
  EXPECT_TRUE(queue.try_push(std::move(ptr)));
  auto r = queue.pop();
  ASSERT_EQ(r.status, PopStatus::kItem);
  if (!r.item) {
    FAIL() << "expected popped item";
    return;
  }
  std::unique_ptr<int> out = std::move(*r.item);
  ASSERT_NE(out, nullptr);
  EXPECT_EQ(*out, 99);
}

}  // namespace
}  // namespace tiering
