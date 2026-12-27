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
struct WaitResult {
  bool slept = false;
  bool stopped = false;
};

class Limiter {
 public:
  Limiter(int rate, Clock& clock)
      : clock_(clock), rate_(rate), tokens_(rate), last_(clock.steady_now()) {}

  WaitResult wait(const std::stop_token& stop = {});

 private:
  Clock& clock_;
  std::mutex mutex_;
  double rate_;
  double tokens_;
  SteadyTime last_;
};

struct Backoff {
  std::chrono::milliseconds base;
  std::chrono::milliseconds maximum;
  // Guards lock independently, so a jitter source shared across guards must be thread-safe.
  std::function<double()> jitter;
  double delay_ms(int& attempts) const;
};

class Breaker {
 public:
  Breaker(int failures, Backoff backoff, Clock& clock, Metrics& metrics);
  bool is_open();
  bool wait_closed(const std::stop_token& stop = {});
  void record_success();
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

class Holdoff {
 public:
  Holdoff(std::size_t capacity, Backoff backoff, Clock& clock, Metrics& metrics);
  bool blocked(const std::string& key);
  void fail(const std::string& key);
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
