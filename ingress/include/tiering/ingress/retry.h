// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <limits>
#include <stop_token>

#include "tiering/clock.h"

namespace tiering::ingress {

// Returns a random integer in [0, inclusive_max].
using RandomSource = std::function<std::int64_t(std::int64_t inclusive_max)>;

// Adds two uint64 values, clamping at UINT64_MAX instead of wrapping.
inline constexpr std::uint64_t saturating_add(std::uint64_t a, std::uint64_t b) noexcept {
  if (std::numeric_limits<std::uint64_t>::max() - a < b) {
    return std::numeric_limits<std::uint64_t>::max();
  }
  return a + b;
}

// Tracks attempt counts and steady-clock elapsed duration for bounded retries.
class RetryBudget {
 public:
  RetryBudget(Clock& clock, int max_attempts, std::chrono::nanoseconds max_elapsed,
              std::chrono::nanoseconds base_backoff, std::chrono::nanoseconds max_backoff);

  SteadyTime deadline() const { return deadline_after(start_time_, max_elapsed_); }

  bool can_attempt() const;
  void record_attempt() noexcept;

  int attempts() const noexcept { return attempts_; }

  std::chrono::nanoseconds elapsed() const;
  std::chrono::nanoseconds remaining() const;

  // Computes a jittered exponential backoff delay clamped to [0, min(max_backoff, remaining)].
  // Returns 0 when the budget is exhausted. A null `rng` returns the deterministic lower bound.
  std::chrono::nanoseconds next_delay(const RandomSource& rng = {}) const;

  // Sleeps via the injected clock for next_delay(rng). Returns false if stopped or exhausted.
  bool sleep(std::stop_token stop, const RandomSource& rng = {});

 private:
  Clock& clock_;
  int max_attempts_;
  std::chrono::nanoseconds max_elapsed_;
  std::chrono::nanoseconds base_backoff_;
  std::chrono::nanoseconds max_backoff_;
  SteadyTime start_time_;
  int attempts_ = 0;
};

}  // namespace tiering::ingress
