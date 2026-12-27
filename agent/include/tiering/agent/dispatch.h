// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once
#include <chrono>
#include <cstddef>
#include <functional>
#include <map>
#include <mutex>
#include <stop_token>
#include <string>

#include "tiering/agent/metrics.h"
#include "tiering/clock.h"

namespace tiering::agent {
// Result of Limiter::wait(). `stopped` is true when `stop` fired before a token was acquired.
struct WaitResult {
  bool slept = false;
  bool stopped = false;
};

// Thread-safe token bucket that limits operations per second. A rate <= 0 disables throttling.
class Limiter {
 public:
  Limiter(int rate, Clock& clock)
      : clock_(clock), rate_(rate), tokens_(rate), last_(clock.steady_now()) {}

  // Blocks until one token is available or `stop` is requested.
  WaitResult wait(const std::stop_token& stop = {});

 private:
  Clock& clock_;
  std::mutex mutex_;
  double rate_;
  double tokens_;
  SteadyTime last_;
};

// Exponential backoff with jitter in [0.5, 1.0) of the capped delay.
struct Backoff {
  std::chrono::milliseconds base;
  std::chrono::milliseconds maximum;
  // Guards lock independently, so a jitter source shared across guards must be thread-safe.
  std::function<double()> jitter;
  // Returns the jittered delay in milliseconds and increments `attempts` up to 30.
  double delay_ms(int& attempts) const;
};

// Thread-safe circuit breaker for transitiond RPC health. A threshold <= 0 disables breaking.
class Breaker {
 public:
  Breaker(int failures, Backoff backoff, Clock& clock, Metrics& metrics);
  // Returns true while open; transitions Open -> Probing once the open window expires.
  bool is_open();
  // Sleeps until the breaker leaves Open, or returns false if `stop` fires first.
  bool wait_closed(const std::stop_token& stop = {});
  // Closes the breaker and resets both failure and consecutive-open counters.
  void record_success();
  // Opens the breaker after `threshold_` consecutive failures (or immediately when Probing).
  void record_failure();

 private:
  std::chrono::nanoseconds remaining();
  enum class State { Closed, Open, Probing };
  int threshold_;
  Backoff backoff_;
  Clock& clock_;
  Metrics& metrics_;
  std::mutex mutex_;
  State state_ = State::Closed;
  int consecutive_ = 0;
  int opens_ = 0;
  SteadyTime until_{};
};

// Bounded per-key exponential backoff map that delays re-dispatch of repeatedly dropped keys.
// Thread-safe; capacity 0 disables holdoff.
class Holdoff {
 public:
  Holdoff(std::size_t capacity, Backoff backoff, Clock& clock, Metrics& metrics);
  // Returns true if `key` is currently inside its backoff window.
  bool blocked(const std::string& key);
  // Extends `key`'s backoff after a drop; when full, evicts idle entries or skips adding `key`.
  void fail(const std::string& key);
  // Removes any backoff state for `key` after a non-dropped job finishes.
  void clear(const std::string& key);
  std::size_t size() const;

 private:
  struct Entry {
    int failures = 0;
    SteadyTime until{};
  };

  std::size_t capacity_;
  Backoff backoff_;
  Clock& clock_;
  Metrics& metrics_;
  mutable std::mutex mutex_;
  std::map<std::string, Entry> entries_;
};
}  // namespace tiering::agent
