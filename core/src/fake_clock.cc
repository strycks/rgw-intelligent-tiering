// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/fake_clock.h"

#include <algorithm>
#include <chrono>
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
