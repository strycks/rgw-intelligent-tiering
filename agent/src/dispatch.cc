// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/agent/dispatch.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <ratio>
#include <stop_token>
#include <string>
#include <utility>

#include "tiering/agent/metrics.h"
#include "tiering/clock.h"

namespace tiering::agent {
using namespace std::chrono_literals;

WaitResult Limiter::wait(const std::stop_token& stop) {
  if (rate_ <= 0) {
    return {};
  }
  bool slept = false;
  while (!stop.stop_requested()) {
    std::unique_lock lock(mutex_);
    const auto now = clock_.steady_now();
    if (now > last_) {
      tokens_ =
          std::min(rate_, tokens_ + std::chrono::duration<double>(now - last_).count() * rate_);
      last_ = now;
    }
    if (tokens_ >= 1) {
      --tokens_;
      return {slept, false};
    }
    auto delay = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::duration<double>((1 - tokens_) / rate_));
    // Unlock before sleeping so other callers can refill or acquire tokens meanwhile.
    lock.unlock();
    slept = true;
    // Only a delay truncated to zero gets 1ms; positive sub-millisecond waits pass through.
    if (!clock_.sleep_for(delay > 0ns ? delay : 1ms, stop)) {
      break;
    }
  }
  return {slept, true};
}

double Backoff::delay_ms(int& attempts) const {
  auto limit = maximum.count();
  if (attempts < 30) {
    if (base.count() <= (limit >> attempts)) {
      limit = base.count() << attempts;
    }
    ++attempts;
  }
  return static_cast<double>(limit) * (0.5 + 0.5 * jitter());
}

Breaker::Breaker(int failures, Backoff backoff, Clock& clock, Metrics& metrics)
    : threshold_(failures), backoff_(std::move(backoff)), clock_(clock), metrics_(metrics) {}

std::chrono::nanoseconds Breaker::remaining() {
  const std::scoped_lock lock(mutex_);
  if (state_ != State::Open) {
    return 0ns;
  }
  auto now = clock_.steady_now();
  if (now < until_) {
    return until_ - now;
  }
  state_ = State::Probing;
  metrics_.breaker_open = 0;
  return 0ns;
}

bool Breaker::is_open() { return remaining() > 0ns; }

bool Breaker::wait_closed(const std::stop_token& stop) {
  while (true) {
    auto delay = remaining();
    if (delay == 0ns) {
      return true;
    }
    if (stop.stop_requested() || !clock_.sleep_for(delay, stop)) {
      return false;
    }
  }
}

void Breaker::record_success() {
  if (threshold_ <= 0) {
    return;
  }
  const std::scoped_lock lock(mutex_);
  state_ = State::Closed;
  consecutive_ = 0;
  opens_ = 0;
  metrics_.breaker_open = 0;
}

void Breaker::record_failure() {
  const std::scoped_lock lock(mutex_);
  // Only a dispatcher can start probing. Old failures can arrive even after expiry.
  if (threshold_ <= 0 || state_ == State::Open) {
    return;
  }
  if (state_ == State::Closed && ++consecutive_ < threshold_) {
    return;
  }
  state_ = State::Open;
  consecutive_ = 0;
  auto delay = std::chrono::duration<double, std::milli>(backoff_.delay_ms(opens_));
  until_ = deadline_after(clock_.steady_now(),
                          std::chrono::duration_cast<std::chrono::nanoseconds>(delay));
  ++metrics_.breaker_opens;
  metrics_.breaker_open = 1;
}

Holdoff::Holdoff(std::size_t capacity, Backoff backoff, Clock& clock, Metrics& metrics)
    : capacity_(capacity), backoff_(std::move(backoff)), clock_(clock), metrics_(metrics) {}

bool Holdoff::blocked(const std::string& key) {
  const std::scoped_lock lock(mutex_);
  auto it = entries_.find(key);
  return it != entries_.end() && clock_.steady_now() < it->second.until;
}

void Holdoff::fail(const std::string& key) {
  if (capacity_ == 0) {
    return;
  }
  const std::scoped_lock lock(mutex_);
  auto now = clock_.steady_now();
  if (entries_.size() >= capacity_ && !entries_.contains(key)) {
    // Only evict entries that stayed idle for a full maximum backoff past expiry so flapping keys
    // do not reset their backoff by churning the table.
    for (auto it = entries_.begin(); it != entries_.end();) {
      if (now >= deadline_after(it->second.until, backoff_.maximum)) {
        it = entries_.erase(it);
      } else {
        ++it;
      }
    }
    if (entries_.size() >= capacity_) {
      ++metrics_.holdoff_full;
      return;
    }
  }
  auto& entry = entries_[key];
  // Holdoff rounds jitter down to whole milliseconds, unlike the breaker.
  auto delay =
      std::chrono::milliseconds(static_cast<std::int64_t>(backoff_.delay_ms(entry.failures)));
  entry.until = deadline_after(now, delay);
  metrics_.holdoff_entries = static_cast<std::int64_t>(entries_.size());
}

void Holdoff::clear(const std::string& key) {
  const std::scoped_lock lock(mutex_);
  if (entries_.erase(key) > 0) {
    metrics_.holdoff_entries = static_cast<std::int64_t>(entries_.size());
  }
}

std::size_t Holdoff::size() const {
  const std::scoped_lock lock(mutex_);
  return entries_.size();
}
}  // namespace tiering::agent
