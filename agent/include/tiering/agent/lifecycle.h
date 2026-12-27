// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <stop_token>
#include <vector>

#include "tiering/agent/config.h"
#include "tiering/agent/job.h"
#include "tiering/agent/lane.h"
#include "tiering/agent/metrics.h"
#include "tiering/agent/reaper.h"
#include "tiering/agent/scheduler.h"
#include "tiering/agent/thread_group.h"
#include "tiering/agent/worker.h"
#include "tiering/clock.h"
#include "tiering/error.h"

namespace tiering::agent {

// Components wired together by run() and once(). Caller retains ownership of all pointed-to
// objects for the full duration of the call.
struct LifecycleDeps {
  const Config& config;
  Clock& clock;
  Scheduler& scheduler;
  Reaper* reaper = nullptr;
  std::vector<Worker*> workers{};
  TransitionLane* lane = nullptr;
  JobQueue& queue;
  InflightSet& inflight;
  WorkerShared& worker_shared;
  Metrics* metrics = nullptr;
  Logger* logger = nullptr;
  DropLogLimiter* drop_log = nullptr;
  // Optional thread factory for background threads; defaults to spawning std::jthread.
  ThreadStarter thread_starter{};
};

// Job outcome counters reported when a single once() pass finishes.
struct OnceSummary {
  std::uint64_t jobs = 0;
  std::uint64_t committed = 0;
  std::uint64_t conflict = 0;
  std::uint64_t deferred = 0;
  std::uint64_t dropped = 0;
};

enum class OnceStatus {
  kOk,
  kStopped,
  kPassError,
};

// Outcome and job summary returned by once().
struct OnceResult {
  OnceStatus status = OnceStatus::kOk;
  OnceSummary summary;
  std::optional<Error> error{};
};

// Starts reaper, workers, scheduler, drop summary timer and metrics timer, then waits until
// `stop` is requested and shuts them down in order: scheduler, reaper, close queue, drain workers
// and lane within shutdown_grace_ms (forcing stop on expiry), final drop summaries, metrics timer.
Result<void> run(const LifecycleDeps& deps, const std::stop_token& stop);

// Runs one scheduler pass without the reaper or drop log limiter and waits for workers and lane.
// Returns summary for success, stop and pass error alike.
OnceResult once(const LifecycleDeps& deps, const Selection& selection, const std::stop_token& stop);

}  // namespace tiering::agent
