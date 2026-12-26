// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/clock.h"

#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <stop_token>
#include <utility>

namespace tiering {

WallTime SystemClock::now() const { return std::chrono::system_clock::now(); }

SteadyTime SystemClock::steady_now() const { return std::chrono::steady_clock::now(); }

bool SystemClock::sleep_for(std::chrono::nanoseconds duration, std::stop_token stop) {
  std::mutex mutex;
  std::condition_variable_any wakeup;
  std::unique_lock lock(mutex);
  wakeup.wait_for(lock, stop, duration, [] { return false; });
  return !stop.stop_requested();
}

bool SystemClock::wait_until(std::unique_lock<std::mutex>& lock,
                             std::condition_variable_any& changed, SteadyTime deadline,
                             std::stop_token stop, const std::function<bool()>& ready) {
  return changed.wait_until(lock, std::move(stop), deadline, ready);
}

}  // namespace tiering
