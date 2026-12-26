// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/ingress/retry.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <limits>
#include <stop_token>
#include <utility>

#include "tiering/clock.h"

namespace tiering::ingress {
namespace {

constexpr auto kMaxDuration = std::chrono::nanoseconds(std::numeric_limits<std::int64_t>::max());

}  // namespace

RetryBudget::RetryBudget(Clock& clock, int max_attempts, std::chrono::nanoseconds max_elapsed,
                         std::chrono::nanoseconds base_backoff,
                         std::chrono::nanoseconds max_backoff)
    : clock_(clock),
      max_attempts_(max_attempts),
      max_elapsed_(max_elapsed),
      base_backoff_(base_backoff),
      max_backoff_(max_backoff),
      start_time_(clock.steady_now()) {}

bool RetryBudget::can_attempt() const {
  if (attempts_ >= max_attempts_) {
    return false;
  }
  return elapsed() < max_elapsed_;
}

void RetryBudget::record_attempt() noexcept { ++attempts_; }

std::chrono::nanoseconds RetryBudget::elapsed() const {
  const SteadyTime now = clock_.steady_now();
  if (now <= start_time_) {
    return std::chrono::nanoseconds::zero();
  }
  return now - start_time_;
}

std::chrono::nanoseconds RetryBudget::remaining() const {
  const auto used = elapsed();
  if (used >= max_elapsed_) {
    return std::chrono::nanoseconds::zero();
  }
  return max_elapsed_ - used;
}

std::chrono::nanoseconds RetryBudget::next_delay(const RandomSource& rng) const {
  if (!can_attempt()) {
    return std::chrono::nanoseconds::zero();
  }

  const auto rem = remaining();
  if (rem <= std::chrono::nanoseconds::zero()) {
    return std::chrono::nanoseconds::zero();
  }

  const int shift = std::max(0, attempts_ - 1);
  const auto cap_val = std::max(std::chrono::nanoseconds::zero(), max_backoff_);
  auto cur = std::max(std::chrono::nanoseconds::zero(), base_backoff_);
  if (cur > cap_val) {
    cur = cap_val;
  }

  // Cap before doubling to avoid signed 64-bit overflow.
  for (int i = 0; i < shift; ++i) {
    if (cur >= cap_val || cur > cap_val / 2) {
      cur = cap_val;
      break;
    }
    cur *= 2;
  }

  // Compute +/-20% jitter without multiplying cur by 6.
  const auto spread = cur / 5;
  auto lo = cur - spread;
  const auto hi_uncapped = (kMaxDuration - cur < spread) ? kMaxDuration : (cur + spread);
  const auto hi = std::min({hi_uncapped, rem, cap_val});
  if (lo > hi) {
    lo = hi;
  }
  if (lo < std::chrono::nanoseconds::zero()) {
    lo = std::chrono::nanoseconds::zero();
  }

  if (!rng || hi <= lo) {
    return lo;
  }

  const std::int64_t span = (hi - lo).count();
  if (span <= 0) {
    return lo;
  }
  const std::int64_t jitter = std::clamp<std::int64_t>(rng(span), 0, span);
  return lo + std::chrono::nanoseconds(jitter);
}

bool RetryBudget::sleep(std::stop_token stop, const RandomSource& rng) {
  if (stop.stop_requested() || !can_attempt()) {
    return false;
  }
  const auto delay = next_delay(rng);
  if (delay <= std::chrono::nanoseconds::zero()) {
    return !stop.stop_requested();
  }
  return clock_.sleep_for(delay, std::move(stop));
}

}  // namespace tiering::ingress
