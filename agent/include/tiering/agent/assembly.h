// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "tiering/agent/config.h"
#include "tiering/agent/dispatch.h"
#include "tiering/agent/metrics.h"
#include "tiering/agent/reaper.h"
#include "tiering/agent/scheduler.h"
#include "tiering/agent/thread_group.h"
#include "tiering/clock.h"
#include "tiering/error.h"
#include "tiering/policy.h"
#include "tiering/store.h"

namespace tiering::agent {

using JitterSource = std::function<double()>;
using ScheduleStoreFactory = std::function<Result<std::unique_ptr<ScheduleStore>>()>;

// Structured startup banner record formatted as a single JSON line.
struct StartupLog {
  std::int64_t day_seconds = 0;
  std::string ns;
  std::int64_t worker_count = 0;
  std::vector<std::uint32_t> ingress_ids;
  std::string transition_socket;
  std::int64_t transition_lane_size = 0;
  std::int64_t transition_lane_capacity = 0;
  Policy policy;
  std::int64_t dispatch_rate_per_sec = 0;
  std::int64_t transitiond_breaker_failures = 0;
  std::int64_t holdoff_max_entries = 0;
  std::int64_t drop_log_full_per_interval = 0;
  std::int64_t agent_shard_count = 0;
  std::int64_t agent_shard_index = 0;
  std::int64_t scheduler_scan_concurrency = 0;
  std::int64_t schedule_reap_workers = 0;
  std::int64_t schedule_reap_ops_per_sec = 0;

  Result<std::string> line() const;
};

StartupLog make_startup_log(const Config& config, std::int64_t day_seconds, std::string ns,
                            std::vector<std::uint32_t> ingress_ids);

// Returns a thread-safe uniform [0, 1) source.
JitterSource make_jitter();
JitterSource make_jitter(std::uint64_t seed);

// Owns optional dispatch guards and the drop log limiter built from Config.
struct DispatchGuard {
  std::unique_ptr<Limiter> limiter;
  std::unique_ptr<Breaker> breaker;
  std::unique_ptr<Holdoff> holdoff;
  std::unique_ptr<DropLogLimiter> drop_log;

  Guard as_guard() const noexcept {
    return Guard{
        .limiter = limiter.get(),
        .breaker = breaker.get(),
        .holdoff = holdoff.get(),
    };
  }
};

// Builds optional dispatch guards and the drop log limiter from config. A zero value disables the
// corresponding limiter, breaker or holdoff.
DispatchGuard build_dispatch_guard(const Config& config, Clock& clock, Metrics& metrics,
                                   JitterSource jitter = {});

// Owns the optional background page-reader stores and empty-schedule-object reaper.
struct ScanAndReaper {
  std::vector<std::unique_ptr<ScheduleStore>> scan_stores;
  std::unique_ptr<Limiter> reap_limiter;
  // Declared after reap_limiter so the reaper stops before the limiter is destroyed.
  std::unique_ptr<Reaper> reaper;
};

// Opens persistent reader stores and reaper stores using `make_store`. On any failure, previously
// opened stores are released before returning the error.
Result<ScanAndReaper> build_scan_and_reaper(const Config& config,
                                            const ScheduleStoreFactory& make_store, Clock& clock,
                                            Metrics& metrics, Logger* logger = nullptr,
                                            ThreadStarter thread_starter = {});

}  // namespace tiering::agent
