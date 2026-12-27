// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/agent/job.h"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <latch>
#include <limits>
#include <random>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "tiering/bounded_queue.h"

namespace tiering::agent {
namespace {
Job make_job(int n) { return {0, {"", "b1"}, 0, 0, "k" + std::to_string(n)}; }

TEST(Job, SeparatesComponentsAndVersions) {
  Job a{10, {"a.b", "c"}, 0, 1, "k"};
  Job b{20, {"a", "b.c"}, 0, 1, "k"};
  EXPECT_NE(a.inflight_key(), b.inflight_key());
  a = b;
  a.key =
      "k\xff"
      "1";
  b.key =
      "k\xff"
      "2";
  EXPECT_NE(a.inflight_key(), b.inflight_key());
}

TEST(Job, FormatsRandomIds) {
  EXPECT_EQ(new_job_id([] { return 171; }), "00000000000000ab");
  auto a = new_job_id();
  auto b = new_job_id();
  for (const auto& id : {a, b}) {
    EXPECT_EQ(id.size(), 16U);
    EXPECT_EQ(id.find_first_not_of("0123456789abcdef"), std::string::npos);
  }
  EXPECT_NE(a, b);
}

TEST(Gc, MatchesGoKeysAndDays) {
  Job a{0, {"", "b1"}, 0, 5, "obj"};
  Job b{0, {"t1", "c0f1.4151.1"}, 0, 17, "photo.jpg\xffv2"};
  EXPECT_EQ(key_to_hex(a.inflight_key()),
            "0000000000000002623100000000000000000000000000000005000000036f626a");
  EXPECT_EQ(key_to_hex(b.inflight_key()),
            "0000000274310000000b633066312e343135312e31000000000000000000000000000000110000000c7068"
            "6f746f2e6a7067ff7632");
  EXPECT_EQ(gc_day(100, a.inflight_key(), 1, 7), 106);
  EXPECT_EQ(gc_day(100, b.inflight_key(), 1, 7), 107);
  for (const auto& j : {a, b}) {
    EXPECT_EQ(gc_day(100, j.inflight_key(), 1, 1), 101);
  }
}

TEST(Gc, SpreadsDeterministically) {
  std::array<int, 7> counts{};
  for (int i = 0; i < 70000; ++i) {
    auto key = make_job(i).inflight_key();
    auto day = gc_day(1000, key, 3, 7);
    ASSERT_TRUE(day);
    ASSERT_GE(*day, 1003);
    ASSERT_LE(*day, 1009);
    EXPECT_EQ(gc_day(1000, key, 3, 7), *day);
    ++counts[static_cast<std::size_t>(*day - 1003)];
  }
  for (int count : counts) {
    EXPECT_GE(count, 8000);
    EXPECT_LE(count, 12000);
  }
}

TEST(Gc, RejectsOverflowAndInvalidRanges) {
  auto key = make_job(0).inflight_key();
  EXPECT_FALSE(gc_day(std::numeric_limits<std::int64_t>::max() - 1, key, 1, 7));
  EXPECT_FALSE(gc_day(0, key, 0, 7));
  EXPECT_FALSE(gc_day(0, key, 1, 0));
}

TEST(InflightSet, HoldsKeyAcrossMovesAndDays) {
  InflightSet set;
  auto j = make_job(1);
  auto a = set.reserve(j);
  if (!a) {
    FAIL() << "expected an item";
  }
  ++j.day;
  EXPECT_FALSE(set.reserve(j));
  auto b = set.reserve(make_job(2));
  if (!b) {
    FAIL() << "expected an item";
  }
  *b = std::move(*a);
  EXPECT_EQ(set.size(), 1U);
  EXPECT_FALSE(set.reserve(j));
  b.reset();
  EXPECT_TRUE(set.reserve(j));
  EXPECT_EQ(set.size(), 0U);
}

TEST(JobQueue, DrainsInOrderAndReleasesRejectedJobs) {
  InflightSet set;
  JobQueue queue(3);
  for (int i = 0; i < 3; ++i) {
    auto item = set.reserve(make_job(i));
    if (!item) {
      FAIL() << "expected an item";
    }
    EXPECT_EQ(queue.push(std::move(*item)), PushStatus::kAccepted);
  }
  EXPECT_EQ(queue.size(), 3U);
  std::stop_source stop;
  stop.request_stop();
  auto extra = set.reserve(make_job(3));
  if (!extra) {
    FAIL() << "expected an item";
  }
  EXPECT_EQ(queue.push(std::move(*extra), stop.get_token()), PushStatus::kStopped);
  EXPECT_EQ(set.size(), 3U);
  queue.close();
  queue.close();
  auto rejected = set.reserve(make_job(4));
  if (!rejected) {
    FAIL() << "expected an item";
  }
  EXPECT_EQ(queue.push(std::move(*rejected)), PushStatus::kClosed);
  EXPECT_EQ(set.size(), 3U);
  for (int i = 0; i < 3; ++i) {
    auto result = queue.pop();
    if (!result.item) {
      FAIL() << "expected an item";
    }
    EXPECT_EQ(result.item->job().key, make_job(i).key);
    EXPECT_FALSE(set.reserve(make_job(i)));
  }
  EXPECT_EQ(queue.pop().status, PopStatus::kClosed);
  EXPECT_EQ(set.size(), 0U);
}

TEST(JobQueue, CloseWakesProducers) {
  InflightSet set;
  JobQueue queue(1);
  auto first = set.reserve(make_job(0));
  if (!first) {
    FAIL() << "expected an item";
  }
  ASSERT_EQ(queue.push(std::move(*first)), PushStatus::kAccepted);
  std::latch ready(3);
  std::vector<std::jthread> producers;
  for (int i = 1; i <= 3; ++i) {
    producers.emplace_back([&, i] {
      auto held = set.reserve(make_job(i));
      ready.count_down();
      if (!held) {
        FAIL() << "expected an item";
      }
      EXPECT_EQ(queue.push(std::move(*held)), PushStatus::kClosed);
    });
  }
  ready.wait();
  queue.close();
  producers.clear();
  EXPECT_EQ(set.size(), 1U);
}

TEST(JobQueue, AccountsForEveryJobDuringStopAndClose) {
  std::mt19937 random(745);
  for (int round = 0; round < 12; ++round) {
    InflightSet set;
    JobQueue queue(4);
    std::array<std::atomic<int>, 400> balance{};
    std::atomic<int> pushed{};
    std::stop_source stop;
    std::vector<std::jthread> threads;
    auto consume = [&](const std::stop_token& token) {
      while (true) {
        auto result = queue.pop(token);
        if (!result.item) {
          return;
        }
        const auto& job = result.item->job();
        EXPECT_FALSE(set.reserve(job));
        --balance.at(static_cast<std::size_t>(job.day));
      }
    };
    for (int i = 0; i < 4; ++i) {
      threads.emplace_back(consume, stop.get_token());
      threads.emplace_back([&, i] {
        for (int n = i; n < 400; n += 4) {
          auto job = make_job(n);
          job.day = n;
          auto held = set.reserve(job);
          if (!held) {
            FAIL() << "expected an item";
          }
          if (queue.push(std::move(*held), stop.get_token()) != PushStatus::kAccepted) {
            return;
          }
          ++balance.at(static_cast<std::size_t>(n));
          ++pushed;
          pushed.notify_all();
        }
      });
    }
    const int target = std::uniform_int_distribution<int>(1, 350)(random);
    for (int n = pushed.load(); n < target; n = pushed.load()) {
      pushed.wait(n);
    }
    if (random() % 2 == 0) {
      stop.request_stop();
    }
    queue.close();
    stop.request_stop();
    threads.clear();
    consume({});
    for (auto& count : balance) {
      EXPECT_EQ(count.load(), 0);
    }
    EXPECT_EQ(set.size(), 0U);
  }
}
}  // namespace
}  // namespace tiering::agent
