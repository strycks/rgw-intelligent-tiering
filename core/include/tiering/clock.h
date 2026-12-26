// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <stop_token>

namespace tiering {

using WallTime = std::chrono::sys_time<std::chrono::nanoseconds>;
using SteadyTime = std::chrono::time_point<std::chrono::steady_clock, std::chrono::nanoseconds>;

// Returns `base + duration`, saturating at SteadyTime::max() on overflow. Non-positive durations
// return `base`.
inline constexpr SteadyTime deadline_after(SteadyTime base,
                                           std::chrono::nanoseconds duration) noexcept {
  if (duration <= std::chrono::nanoseconds::zero()) {
    return base;
  }
  const auto remaining_max = SteadyTime::max() - base;
  if (duration >= remaining_max) {
    return SteadyTime::max();
  }
  return base + duration;
}

// Time as the services see it. Injected so tests control days, leases and backoff.
class Clock {
 public:
  virtual ~Clock() = default;

  // For day indexes and values that other hosts read, such as lease deadlines.
  virtual WallTime now() const = 0;
  // For intervals inside one process; not affected by clock adjustments.
  virtual SteadyTime steady_now() const = 0;
  // Returns false if a stop was requested before the duration passed.
  virtual bool sleep_for(std::chrono::nanoseconds duration, std::stop_token stop) = 0;
  // Waits until ready() is true, the deadline passes or a stop is requested, and returns ready().
  virtual bool wait_until(std::unique_lock<std::mutex>& lock, std::condition_variable_any& changed,
                          SteadyTime deadline, std::stop_token stop,
                          const std::function<bool()>& ready) = 0;
};

class SystemClock final : public Clock {
 public:
  WallTime now() const override;
  SteadyTime steady_now() const override;
  bool sleep_for(std::chrono::nanoseconds duration, std::stop_token stop) override;
  bool wait_until(std::unique_lock<std::mutex>& lock, std::condition_variable_any& changed,
                  SteadyTime deadline, std::stop_token stop,
                  const std::function<bool()>& ready) override;
};

}  // namespace tiering
