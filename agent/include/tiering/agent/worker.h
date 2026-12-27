// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "tiering/agent/config.h"
#include "tiering/agent/control_cache.h"
#include "tiering/agent/countersum.h"
#include "tiering/agent/dispatch.h"
#include "tiering/agent/job.h"
#include "tiering/agent/metrics.h"
#include "tiering/agent/pending_cache.h"
#include "tiering/clock.h"
#include "tiering/error.h"
#include "tiering/store.h"
#include "tiering/tiering_state.h"
#include "tiering/transition.h"

namespace tiering::agent {
// Dependencies shared by all workers and the transition lane.
struct WorkerShared {
  const Config& config;
  std::int64_t day_seconds;
  std::vector<std::uint32_t> ingress_ids;
  Clock& clock;
  TransitionClient& client;
  Metrics& metrics;
  InflightSet& inflight;
  ControlCache& controls;
  PendingCache& pending;
  Breaker& breaker;
  Holdoff& holdoff;
  // Worker and lane threads may call both callbacks concurrently.
  std::function<void(const JobLog&)> emit;
  std::function<void(const DiagLog&)> diagnostic{};
};

// Per-thread stores and random source owned exclusively by one Worker or lane thread.
struct WorkerResources {
  std::unique_ptr<StateStore> state;
  std::unique_ptr<CounterStore> counters;
  std::unique_ptr<ScheduleStore> schedule;
  std::unique_ptr<ControlStore> control;
  std::function<std::uint64_t()> random;
};

// Optional callbacks invoked at key state-machine boundaries during fault-injection tests.
struct WorkerHooks {
  std::function<void()> after_claim{};
  std::function<void()> after_commit{};
  std::function<void(const std::string&)> after_counters{};
};

class TransitionLane;

// Evaluates one object job at a time: validates bucket state, reads tiering state and counters,
// calls transitiond, and updates state with compare-and-swap (schedule writes are unversioned).
// Each Worker owns thread-local stores; multiple instances may share WorkerShared concurrently.
class Worker {
  friend class TransitionLane;

 public:
  Worker(WorkerShared& shared, WorkerResources resources, WorkerHooks hooks = {})
      : shared_(shared), stores_(std::move(resources)), hooks_(std::move(hooks)) {}

  // Evaluates `job` on the calling thread. If a transition is needed, hands the claim to `lane`
  // (or finishes on the caller if the handoff is refused); otherwise finishes before returning.
  void handle(InflightSet::Reservation job, TransitionLane& lane, const std::stop_token& stop = {});
  // Runs evaluation and any transition synchronously on the calling thread and returns the log.
  JobLog process(InflightSet::Reservation job, const std::stop_token& stop = {});

 private:
  enum class ResultCode { Committed, Deferred, Conflict, Dropped };

  // Mutable per-job state carrying the inflight reservation until finish() releases it.
  struct Task {
    explicit Task(InflightSet::Reservation reservation, SteadyTime start_time);
    InflightSet::Reservation held;

    const Job& job() const { return held.job(); }

    SteadyTime start;
    JobLog log;
    std::string oid;
    std::string bucket_name;
    std::string raw;
    TieringState state;
    std::int64_t total = 0;
    bool delete_error = false;
    bool invalidate = false;
    std::optional<std::uint64_t> lease;
    ResultCode drop(std::string reason);
  };

  // Verified transition target handed from evaluate() to execute(), possibly across threads.
  struct Claim {
    std::uint64_t mtime;
    int want;
    bool hint;
  };

  using Evaluation = std::variant<ResultCode, Claim>;
  Evaluation resume(Task& t, const ObjectSnapshot& object);
  ResultCode execute(Task& t, const Claim& claim, const std::stop_token& stop);
  TransitionOutcome retry(const Task& t, std::uint64_t mtime, const std::stop_token& stop);
  ResultCode commit(Task& t, TransitionOutcome outcome, int want, bool hint);
  ResultCode defer(Task& t, TransitionOutcome outcome);
  Evaluation evaluate(Task& t, const std::stop_token& stop);
  Evaluation discover(Task& t, const Snapshot& snap, const std::stop_token& stop);
  Evaluation score(Task& t, const ObjectSnapshot& object);
  ResultCode mark_deleted(Task& t);
  ResultCode tombstone(Task& t);
  ResultCode collect(Task& t, const Snapshot& snap);
  ResultCode gc_wait(Task& t);
  ResultCode conflict(Task& t);
  ResultCode schedule(Task& t, std::int64_t next = -1, bool hint = false);
  bool insert(Task& t, std::int64_t day);
  void remove_closed(Task& t);
  enum class Cas { Applied, Conflict, Dropped };
  // Maps a `t.raw` -> `desired` CAS (or compare-and-delete when `desired` is null), resolving
  // unknown write outcomes with a follow-up read before returning.
  Cas cas(Task& t, const TieringState* desired);
  // Persists `next`, flags invalidation for finish() (even if inserts fail), and calls schedule().
  // With next < 0 and no hint it inserts nothing; set `repair` false to report conflict directly.
  ResultCode save(Task& t, const TieringState& next, bool repair = true, bool hint = false);
  // Maps permanent RADOS errors to "rados_permanent" and increments the metric; otherwise returns
  // `step`.
  std::string reason(std::string step, const Error& error);
  // Returns the day index for `now`, or -1 when `now` precedes the Unix epoch or day_seconds is
  // invalid.
  std::int64_t day(WallTime now) const;
  static std::uint64_t millis(WallTime now);
  // Returns false unless the response answers `request`, allowing an empty job ID only on overload
  // or shutdown replies.
  static bool accepts(const TransitionRequest& request, const TransitionResponse& response);
  // Finalizes metrics, pending cache, and holdoff, releases the inflight reservation, and calls
  // emit() once (the emitter itself may suppress or ignore a failed write).
  JobLog finish(Task& t, ResultCode code);
  WorkerShared& shared_;
  WorkerResources stores_;
  WorkerHooks hooks_;
};
}  // namespace tiering::agent
