// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/fake_clock.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <stop_token>

#include "tiering/clock.h"

namespace tiering {

WallTime FakeClock::now() const {
  const std::scoped_lock lock(mutex_);
  return wall_;
}

SteadyTime FakeClock::steady_now() const {
  const std::scoped_lock lock(mutex_);
  return steady_;
}

bool FakeClock::sleep_for(std::chrono::nanoseconds duration, std::stop_token stop) {
  if (stop.stop_requested()) {
    return false;
  }
  advance(std::max(duration, std::chrono::nanoseconds::zero()));
  return true;
}

bool FakeClock::wait_until(std::unique_lock<std::mutex>& lock, std::condition_variable_any& changed,
                           SteadyTime deadline, std::stop_token stop,
                           const std::function<bool()>& ready) {
  // Poll every real millisecond so advance() from another thread is observed without keeping a
  // waiter list on the clock.
  while (!ready()) {
    if (stop.stop_requested() || steady_now() >= deadline) {
      return ready();
    }
    changed.wait_for(lock, stop, std::chrono::milliseconds(1), ready);
  }
  return true;
}

void FakeClock::advance(std::chrono::nanoseconds duration) {
  const std::scoped_lock lock(mutex_);
  wall_ += duration;
  steady_ += duration;
}

void FakeClock::set_wall(WallTime time) {
  const std::scoped_lock lock(mutex_);
  wall_ = time;
}

}  // namespace tiering
