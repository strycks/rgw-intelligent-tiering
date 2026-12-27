// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <span>
#include <sstream>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <utility>
#include <vector>

#include "tiering/agent/config.h"
#include "tiering/agent/control_cache.h"
#include "tiering/agent/dispatch.h"
#include "tiering/agent/job.h"
#include "tiering/agent/metrics.h"
#include "tiering/agent/pending_cache.h"
#include "tiering/agent/worker.h"
#include "tiering/clock.h"
#include "tiering/error.h"
#include "tiering/fake_pools.h"
#include "tiering/tiering_state.h"
#include "tiering/transition.h"

namespace tiering::agent::lifecycle_test {

using namespace std::chrono_literals;

class ControlledClock final : public Clock {
 public:
  explicit ControlledClock(WallTime start) : wall_(start) {}

  ControlledClock(const ControlledClock&) = delete;
  ControlledClock& operator=(const ControlledClock&) = delete;
  ControlledClock(ControlledClock&&) = delete;
  ControlledClock& operator=(ControlledClock&&) = delete;
  ~ControlledClock() override = default;

  WallTime now() const override {
    const std::scoped_lock lock(mutex_);
    return wall_;
  }

  SteadyTime steady_now() const override {
    const std::scoped_lock lock(mutex_);
    return steady_;
  }

  bool sleep_for(std::chrono::nanoseconds duration, std::stop_token stop) override {
    if (stop.stop_requested()) {
      return false;
    }
    if (duration <= 0ns) {
      return true;
    }
    const auto target = deadline_after(steady_now(), duration);
    std::mutex wait_mutex;
    std::condition_variable_any cv;
    std::unique_lock lock(wait_mutex);
    (void)wait_until(lock, cv, target, stop, [] { return false; });
    return !stop.stop_requested() && steady_now() >= target;
  }

  bool wait_until(std::unique_lock<std::mutex>& lock, std::condition_variable_any& changed,
                  SteadyTime deadline, std::stop_token stop,
                  const std::function<bool()>& ready) override {
    WaiterGuard reg(*this, &changed);
    // advance() cannot take the caller's mutex, so its notification can fall between the check and
    // the wait. Looking again every real millisecond keeps that from blocking forever.
    while (!ready() && !stop.stop_requested() && steady_now() < deadline) {
      changed.wait_for(lock, stop, std::chrono::milliseconds(1), ready);
    }
    return ready();
  }

  void advance(std::chrono::nanoseconds duration) {
    const std::scoped_lock lock(mutex_);
    wall_ += duration;
    steady_ += duration;
    // Waiters unregister before destroying their condition variables.
    for (auto* cv : waiters_) {
      cv->notify_all();
    }
  }

  std::size_t waiter_count() const {
    const std::scoped_lock lock(mutex_);
    return waiters_.size();
  }

 private:
  struct WaiterGuard {
    ControlledClock& clock;
    std::condition_variable_any* cv;

    WaiterGuard(ControlledClock& c, std::condition_variable_any* cond) : clock(c), cv(cond) {
      const std::scoped_lock lock(clock.mutex_);
      clock.waiters_.push_back(cv);
    }

    WaiterGuard(const WaiterGuard&) = delete;
    WaiterGuard& operator=(const WaiterGuard&) = delete;
    WaiterGuard(WaiterGuard&&) = delete;
    WaiterGuard& operator=(WaiterGuard&&) = delete;

    ~WaiterGuard() {
      const std::scoped_lock lock(clock.mutex_);
      std::erase(clock.waiters_, cv);
    }
  };

  mutable std::mutex mutex_;
  WallTime wall_;
  SteadyTime steady_{};
  std::vector<std::condition_variable_any*> waiters_;
};

class SafeBuffer final : public std::streambuf {
 public:
  std::string str() const {
    const std::scoped_lock lock(mutex_);
    return data_;
  }

  std::vector<nlohmann::json> parse_lines() const {
    const auto text = str();
    std::vector<nlohmann::json> out;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
      if (!line.empty()) {
        out.push_back(nlohmann::json::parse(line));
      }
    }
    return out;
  }

 protected:
  int_type overflow(int_type ch) override {
    if (ch != traits_type::eof()) {
      const std::scoped_lock lock(mutex_);
      data_.push_back(static_cast<char>(ch));
    }
    return ch;
  }

  std::streamsize xsputn(const char* s, std::streamsize count) override {
    const std::scoped_lock lock(mutex_);
    data_.append(s, static_cast<std::size_t>(count));
    return count;
  }

 private:
  mutable std::mutex mutex_;
  std::string data_;
};

struct FakeTransition final : TransitionClient {
  using Callback =
      std::function<Result<TransitionResponse>(const TransitionRequest&, const std::stop_token&)>;
  ObjectSnapshot object{42, 0, 1024, "STANDARD", true, true};
  Callback lookup;
  Callback move;
  std::atomic<int> discoveries{0};
  std::atomic<int> moves{0};

  Result<TransitionResponse> discover(const TransitionRequest& req, std::chrono::nanoseconds,
                                      std::stop_token stop) override {
    ++discoveries;
    if (lookup) {
      return lookup(req, stop);
    }
    return TransitionResponse{TransitionOutcome::kDiscovered, 0, object, 0, req.job_id, {}};
  }

  Result<TransitionResponse> transition(const TransitionRequest& req, std::chrono::nanoseconds,
                                        std::stop_token stop) override {
    ++moves;
    if (move) {
      return move(req, stop);
    }
    return TransitionResponse{TransitionOutcome::kCompleted, 0, {}, 0, req.job_id, {}};
  }
};

inline Config base_config() {
  Config cfg;
  cfg.policy = Policy{
      .ewma_alpha = 0.5,
      .tiers =
          {
              {"STANDARD", {}, 1.0},
              {"COLD", {}, 0.25},
              {"GLACIER", {}, 0.0},
          },
      .min_object_size_bytes = 0,
      .defer_days = 0,
      .max_eval_horizon_days = 365,
  };
  cfg.scheduler_tick_ms = 3600000;
  cfg.close_grace_ms = 0;
  cfg.metrics_interval_ms = 0;
  cfg.shutdown_grace_ms = 5000;
  cfg.lease_ms = 60000;
  cfg.discover_rpc_timeout_ms = 10000;
  cfg.transition_rpc_timeout_ms = 10000;
  cfg.transition_max_attempts = 1;
  cfg.retry_base_ms = 1;
  cfg.retry_max_ms = 5;
  cfg.gc_after_days = 1;
  cfg.gc_spread_days = 1;
  return cfg;
}

inline void seed_state(FakePools& pools, const std::string& oid, const std::string& key,
                       const TieringState& st) {
  auto data = encode_tiering_state(st);
  if (data) {
    pools.set(FakePool::State, oid, key,
              {reinterpret_cast<const char*>(data->data()), data->size()});
  }
}

inline std::optional<TieringState> read_state(FakePools& pools, const std::string& oid,
                                              const std::string& key) {
  auto raw = pools.get(FakePool::State, oid, key);
  if (!raw) {
    return std::nullopt;
  }
  auto decoded = decode_tiering_state(std::as_bytes(std::span(*raw)));
  if (!decoded) {
    return std::nullopt;
  }
  return *decoded;
}

inline bool has_schedule(FakePools& pools, const std::string& oid, const std::string& key) {
  return pools.get(FakePool::Schedule, oid, key).has_value();
}

inline InflightSet::Reservation must_reserve(InflightSet& inflight, Job job) {
  auto res = inflight.reserve(std::move(job));
  if (!res.has_value()) {
    throw std::logic_error("unexpected duplicate inflight reservation");
  }
  return std::move(*res);
}

struct SharedFixture {
  FakeTransition client;
  ControlCache controls;
  PendingCache pending;
  Backoff backoff{1ms, 2ms, [] { return 0.0; }};
  Breaker breaker;
  Holdoff holdoff;
  WorkerShared shared;

  SharedFixture(const Config& cfg, Clock& clock, Metrics& metrics, InflightSet& inflight)
      : breaker(0, backoff, clock, metrics),
        holdoff(0, backoff, clock, metrics),
        shared{cfg,      60,       {1},     clock,   client,  metrics,
               inflight, controls, pending, breaker, holdoff, {}} {}
};

}  // namespace tiering::agent::lifecycle_test
