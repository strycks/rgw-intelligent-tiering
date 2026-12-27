// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <gtest/gtest.h>

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iomanip>
#include <latch>
#include <mutex>
#include <span>
#include <sstream>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include "tiering/agent/closed_day.h"
#include "tiering/agent/config.h"
#include "tiering/agent/job.h"
#include "tiering/clock.h"
#include "tiering/error.h"
#include "tiering/fake_clock.h"
#include "tiering/store.h"

namespace tiering::agent {

using namespace std::chrono_literals;

inline WallTime unix_time(std::int64_t seconds) { return WallTime{std::chrono::seconds(seconds)}; }

inline void insert_key(ScheduleStore& store, std::string_view oid, std::string_view key) {
  const std::string k(key);
  ASSERT_TRUE(store.insert(oid, {&k, 1}));
}

inline void make_empty_oid(ScheduleStore& store, std::string_view oid) {
  const std::string k = "temp";
  ASSERT_TRUE(store.insert(oid, {&k, 1}));
  ASSERT_TRUE(store.remove_key(oid, k));
}

inline Job pop_job(JobQueue& queue) {
  auto result = queue.pop();
  if (!result.item) {
    ADD_FAILURE() << "expected queued job";
    return {};
  }
  return result.item->job();
}

inline std::int64_t closed_now(const Clock& clock, const Config& cfg, std::int64_t ds = 60) {
  const auto sec = std::chrono::floor<std::chrono::seconds>(clock.now().time_since_epoch()).count();
  const auto day = closed_day(sec, cfg.close_grace_ms, ds);
  EXPECT_TRUE(day);
  return day.value_or(0);
}

inline std::string two_digits(int value) {
  std::ostringstream out;
  out << std::setw(2) << std::setfill('0') << value;
  return out.str();
}

class Gate {
 public:
  void open() {
    {
      const std::scoped_lock lock(mutex_);
      open_ = true;
    }
    cv_.notify_all();
  }

  void wait() {
    std::unique_lock lock(mutex_);
    cv_.wait(lock, [this] { return open_; });
  }

 private:
  std::mutex mutex_;
  std::condition_variable cv_;
  bool open_ = false;
};

struct CountingSleepClock final : Clock {
  explicit CountingSleepClock(WallTime start) : clock(start) {}

  FakeClock clock;
  mutable std::mutex mutex;
  std::chrono::nanoseconds total_sleep = 0ns;
  std::vector<std::chrono::nanoseconds> sleeps;
  std::function<bool(std::chrono::nanoseconds, const std::stop_token&)> on_sleep{};

  WallTime now() const override { return clock.now(); }

  SteadyTime steady_now() const override { return clock.steady_now(); }

  bool sleep_for(std::chrono::nanoseconds duration, std::stop_token stop) override {
    if (on_sleep) {
      return on_sleep(duration, stop);
    }
    if (stop.stop_requested()) {
      return false;
    }
    {
      const std::scoped_lock lock(mutex);
      total_sleep += duration;
      sleeps.push_back(duration);
    }
    clock.advance(duration);
    return true;
  }

  bool wait_until(std::unique_lock<std::mutex>& lock, std::condition_variable_any& changed,
                  SteadyTime deadline, std::stop_token stop,
                  const std::function<bool()>& ready) override {
    return clock.wait_until(lock, changed, deadline, stop, ready);
  }
};

struct BlockingSleepClock final : Clock {
  explicit BlockingSleepClock(WallTime start) : clock(start) {}

  FakeClock clock;
  std::latch entered{1};
  std::mutex mutex;
  std::condition_variable_any cv;

  WallTime now() const override { return clock.now(); }

  SteadyTime steady_now() const override { return clock.steady_now(); }

  bool sleep_for(std::chrono::nanoseconds /*duration*/, std::stop_token stop) override {
    entered.count_down();
    std::unique_lock lock(mutex);
    cv.wait(lock, stop, [] { return false; });
    return false;
  }

  bool wait_until(std::unique_lock<std::mutex>& lock, std::condition_variable_any& changed,
                  SteadyTime deadline, std::stop_token stop,
                  const std::function<bool()>& ready) override {
    return clock.wait_until(lock, changed, deadline, stop, ready);
  }
};

struct StubScheduleStore final : ScheduleStore {
  std::function<Result<void>(const ObjectVisitor&, const std::stop_token&)> on_list{};
  std::function<Result<VersionedKeyPage>(std::string_view, std::string_view, std::size_t)>
      on_page{};
  int remove_if_version_calls = 0;

  Result<void> list_objects(const ObjectVisitor& visit, std::stop_token stop) override {
    if (on_list) {
      return on_list(visit, stop);
    }
    return visit("1..b.0.0");
  }

  Result<VersionedKeyPage> read_page(std::string_view oid, std::string_view start_after,
                                     std::size_t max) override {
    return on_page(oid, start_after, max);
  }

  Result<bool> has_key(std::string_view, std::string_view) override { return false; }

  Result<void> insert(std::string_view, std::span<const std::string>) override { return {}; }

  Result<void> remove_key(std::string_view, std::string_view) override { return {}; }

  Result<void> remove_object(std::string_view) override { return {}; }

  Result<void> remove_object_if_version(std::string_view, std::uint64_t) override {
    ++remove_if_version_calls;
    return {};
  }
};

}  // namespace tiering::agent
