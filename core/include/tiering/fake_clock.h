// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <stop_token>

#include "tiering/clock.h"

namespace tiering {

// Moves only when told to. A sleep returns at once and advances the clock by its duration, so code
// with backoff runs instantly and the slept time is visible in now(). Safe to share between
// threads.
class FakeClock final : public Clock {
 public:
  explicit FakeClock(WallTime start) : wall_(start) {}

  WallTime now() const override;
  SteadyTime steady_now() const override;
  bool sleep_for(std::chrono::nanoseconds duration, std::stop_token stop) override;
  bool wait_until(std::unique_lock<std::mutex>& lock, std::condition_variable_any& changed,
                  SteadyTime deadline, std::stop_token stop,
                  const std::function<bool()>& ready) override;

  // Moves both clocks forward.
  void advance(std::chrono::nanoseconds duration);
  // Steps the wall clock only, possibly backwards, as a time adjustment does.
  void set_wall(WallTime time);

 private:
  mutable std::mutex mutex_;
  WallTime wall_;
  SteadyTime steady_{};
};

}  // namespace tiering
