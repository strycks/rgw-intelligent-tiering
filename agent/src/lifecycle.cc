// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/agent/lifecycle.h"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <functional>
#include <mutex>
#include <stop_token>
#include <thread>
#include <utility>

#include "tiering/agent/job.h"
#include "tiering/agent/lane.h"
#include "tiering/agent/metrics.h"
#include "tiering/agent/scheduler.h"
#include "tiering/agent/thread_group.h"
#include "tiering/agent/worker.h"
#include "tiering/bounded_queue.h"
#include "tiering/clock.h"
#include "tiering/error.h"

namespace tiering::agent {
namespace {

std::function<void(const JobLog&)> make_run_emitter(Clock& clock, Logger* logger,
                                                    DropLogLimiter* drop_log) {
  return [&clock, logger, drop_log](const JobLog& log) {
    // Each dropped job in run mode is logged once or counted once in suppressed.
    if (drop_log != nullptr && log.result == "dropped" && !drop_log->allow(log.drop_reason)) {
      return;
    }
    if (logger != nullptr) {
      if (const auto res = logger->write(log.line(clock.now())); !res) {
        // Logging is best-effort.
      }
    }
  };
}

std::function<void(const JobLog&)> make_once_emitter(Clock& clock, Logger* logger) {
  return [&clock, logger](const JobLog& log) {
    if (logger != nullptr) {
      if (const auto res = logger->write(log.line(clock.now())); !res) {
        // Logging is best-effort.
      }
    }
  };
}

void run_periodic(Clock& clock, std::chrono::milliseconds interval, const std::stop_token& stop,
                  const std::function<void()>& task) {
  if (interval <= std::chrono::milliseconds::zero()) {
    return;
  }
  std::mutex mutex;
  std::condition_variable_any wakeup;
  std::unique_lock lock(mutex);
  auto next = deadline_after(clock.steady_now(), interval);
  while (!stop.stop_requested()) {
    const auto now = clock.steady_now();
    // Skip missed ticks instead of firing back-to-back after a slow callback.
    if (now >= next) {
      next = deadline_after(now, interval);
    }
    clock.wait_until(lock, wakeup, next, stop, [] { return false; });
    if (stop.stop_requested()) {
      return;
    }
    lock.unlock();
    task();
    lock.lock();
    next = deadline_after(next, interval);
  }
}

void flush_drop_summaries(Clock& clock, Logger* logger, DropLogLimiter* drop_log) {
  if (drop_log == nullptr || logger == nullptr) {
    return;
  }
  for (const auto& summary : drop_log->flush(clock.now())) {
    if (const auto res = logger->write(summary.line()); !res) {
      // Summary logging is best-effort during background flush and shutdown.
    }
  }
}

// Temporarily replaces WorkerShared::emit for the lifetime of run() or once(), restoring the
// previous callback on exit.
class EmitGuard {
 public:
  EmitGuard(WorkerShared& shared, std::function<void(const JobLog&)> emitter)
      : shared_(shared), previous_(std::exchange(shared.emit, std::move(emitter))) {}

  EmitGuard(const EmitGuard&) = delete;
  EmitGuard& operator=(const EmitGuard&) = delete;
  EmitGuard(EmitGuard&&) = delete;
  EmitGuard& operator=(EmitGuard&&) = delete;

  ~EmitGuard() { shared_.emit = std::move(previous_); }

 private:
  WorkerShared& shared_;
  std::function<void(const JobLog&)> previous_;
};

// Owns the worker threads draining JobQueue and guarantees stop/join on destruction.
class WorkerPool {
 public:
  explicit WorkerPool(const LifecycleDeps& deps) : deps_(deps) {}

  WorkerPool(const WorkerPool&) = delete;
  WorkerPool& operator=(const WorkerPool&) = delete;
  WorkerPool(WorkerPool&&) = delete;
  WorkerPool& operator=(WorkerPool&&) = delete;

  ~WorkerPool() {
    stop_all();
    join();
  }

  Result<void> start() {
    for (Worker* worker : deps_.workers) {
      if (worker == nullptr) {
        stop_all();
        join();
        return fail(ErrorKind::kInvalid, "worker pointer cannot be null");
      }
    }
    threads_.reserve(deps_.workers.size());
    for (Worker* worker : deps_.workers) {
      try {
        threads_.start(deps_.thread_starter,
                       [this, worker](const std::stop_token& /*unused*/) { work(worker); });
      } catch (const std::exception& e) {
        stop_all();
        join();
        return fail(ErrorKind::kPermanent, e.what());
      }
    }
    return {};
  }

  bool wait_until(Clock& clock, SteadyTime deadline) {
    return threads_.wait_until(clock, deadline);
  }

  bool wait_idle(const std::stop_token& stop) { return threads_.wait_idle(stop); }

  void request_stop() noexcept { stop_.request_stop(); }

  void stop_all() noexcept {
    stop_.request_stop();
    deps_.queue.close();
    if (deps_.lane != nullptr) {
      deps_.lane->stop();
    }
  }

  void join() { threads_.join(); }

 private:
  void work(Worker* worker) {
    const auto token = stop_.get_token();
    for (;;) {
      auto popped = deps_.queue.pop(token);
      if (popped.status != PopStatus::kItem || !popped.item) {
        return;
      }
      if (deps_.lane != nullptr) {
        worker->handle(std::move(*popped.item), *deps_.lane, token);
      } else {
        (void)worker->process(std::move(*popped.item), token);
      }
    }
  }

  const LifecycleDeps& deps_;
  std::stop_source stop_;
  ThreadGroup threads_;
};

OnceSummary build_summary(const LifecycleDeps& deps) {
  if (deps.metrics == nullptr) {
    return {};
  }
  const auto q_len = static_cast<std::int64_t>(deps.queue.size());
  const auto inf_len = static_cast<std::int64_t>(deps.inflight.size());
  const auto snap = deps.metrics->snapshot(deps.clock.now(), q_len, inf_len);
  return OnceSummary{
      .jobs = snap.jobs_done,
      .committed = snap.result_committed,
      .conflict = snap.result_conflict,
      .deferred = snap.result_deferred,
      .dropped = snap.result_dropped,
  };
}

void wait_for_stop(const std::stop_token& stop) {
  if (stop.stop_requested()) {
    return;
  }
  std::mutex mutex;
  std::condition_variable_any cv;
  std::unique_lock lock(mutex);
  cv.wait(lock, stop, [] { return false; });
}

}  // namespace

Result<void> run(const LifecycleDeps& deps, const std::stop_token& stop) {
  EmitGuard emit_guard(deps.worker_shared,
                       make_run_emitter(deps.clock, deps.logger, deps.drop_log));
  WorkerPool workers(deps);
  if (const auto started = workers.start(); !started) {
    if (deps.lane != nullptr) {
      deps.lane->wait();
    }
    return started;
  }

  std::stop_source reap_stop;
  std::stop_source sched_stop;
  std::stop_source drop_log_stop;
  std::stop_source metrics_stop;

  std::jthread sched_thread;
  std::jthread drop_log_thread;
  std::jthread metrics_thread;

  auto abort_all = [&] {
    // Stop producers before consumers; join workers and lane before flushing so no further drops
    // arrive during the final summary write.
    sched_stop.request_stop();
    sched_thread = {};
    if (deps.reaper != nullptr) {
      reap_stop.request_stop();
      deps.reaper->stop();
    }
    workers.stop_all();
    workers.join();
    if (deps.lane != nullptr) {
      deps.lane->wait();
    }
    drop_log_stop.request_stop();
    drop_log_thread = {};
    flush_drop_summaries(deps.clock, deps.logger, deps.drop_log);
    metrics_stop.request_stop();
    metrics_thread = {};
  };

  if (deps.reaper != nullptr) {
    try {
      deps.reaper->start(reap_stop.get_token());
    } catch (const std::exception& e) {
      abort_all();
      return fail(ErrorKind::kPermanent, e.what());
    }
  }

  try {
    sched_thread = spawn_thread(deps.thread_starter, [&](const std::stop_token& /*unused*/) {
      if (const auto res = deps.scheduler.run(sched_stop.get_token()); !res) {
        // Scheduler records non-cancellation errors internally.
      }
    });
  } catch (const std::exception& e) {
    abort_all();
    return fail(ErrorKind::kPermanent, e.what());
  }

  if (deps.drop_log != nullptr && deps.drop_log->interval_ms() > 0 && deps.logger != nullptr) {
    try {
      const auto interval = std::chrono::milliseconds(deps.drop_log->interval_ms());
      drop_log_thread = spawn_thread(deps.thread_starter, [&, interval](const std::stop_token&) {
        run_periodic(deps.clock, interval, drop_log_stop.get_token(),
                     [&] { flush_drop_summaries(deps.clock, deps.logger, deps.drop_log); });
      });
    } catch (const std::exception& e) {
      abort_all();
      return fail(ErrorKind::kPermanent, e.what());
    }
  }

  if (deps.config.metrics_interval_ms > 0 && deps.metrics != nullptr && deps.logger != nullptr) {
    try {
      const auto interval = deps.config.metrics_interval();
      metrics_thread = spawn_thread(deps.thread_starter, [&, interval](const std::stop_token&) {
        run_periodic(deps.clock, interval, metrics_stop.get_token(), [&] {
          const auto q_len = static_cast<std::int64_t>(deps.queue.size());
          const auto inf_len = static_cast<std::int64_t>(deps.inflight.size());
          const auto snap = deps.metrics->snapshot(deps.clock.now(), q_len, inf_len);
          if (const auto res = deps.logger->write(snap.line()); !res) {
            // Metrics logging is best-effort.
          }
        });
      });
    } catch (const std::exception& e) {
      abort_all();
      return fail(ErrorKind::kPermanent, e.what());
    }
  }

  wait_for_stop(stop);

  // 1. Stop scheduler and wait for it.
  sched_stop.request_stop();
  sched_thread = {};

  // 2. Stop reaper after scheduler has stopped and wait for it.
  if (deps.reaper != nullptr) {
    reap_stop.request_stop();
    deps.reaper->stop();
  }

  // 3. Close queue; grace period starts after queue close.
  deps.queue.close();
  const auto grace_deadline = deadline_after(deps.clock.steady_now(), deps.config.shutdown_grace());

  // 4. Wait for workers to empty the queue, then close and wait for lane. On grace expiry, stop
  // both workers and lane and wait for them.
  bool forced_stop = false;
  if (!workers.wait_until(deps.clock, grace_deadline)) {
    forced_stop = true;
    workers.request_stop();
    if (deps.lane != nullptr) {
      deps.lane->stop();
    }
  }
  workers.join();

  if (deps.lane != nullptr) {
    if (!forced_stop) {
      deps.lane->close();
      if (!deps.lane->wait_until(deps.clock, grace_deadline)) {
        deps.lane->stop();
      }
    }
    deps.lane->wait();
  }

  // 5. Stop drop summary timer, then emit final summaries.
  drop_log_stop.request_stop();
  drop_log_thread = {};
  flush_drop_summaries(deps.clock, deps.logger, deps.drop_log);

  // 6. Stop metrics timer and wait for it.
  metrics_stop.request_stop();
  metrics_thread = {};

  return {};
}

OnceResult once(const LifecycleDeps& deps, const Selection& selection,
                const std::stop_token& stop) {
  EmitGuard emit_guard(deps.worker_shared, make_once_emitter(deps.clock, deps.logger));
  WorkerPool workers(deps);
  if (const auto started = workers.start(); !started) {
    if (deps.lane != nullptr) {
      deps.lane->wait();
    }
    return OnceResult{
        .status = OnceStatus::kPassError,
        .summary = build_summary(deps),
        .error = started.error(),
    };
  }

  const auto pass_res = deps.scheduler.run_pass(selection, stop);
  deps.queue.close();

  bool grace_started = false;
  bool forced_stop = false;
  SteadyTime grace_deadline{};

  // Let queued work drain normally until stop fires; only start the grace deadline once stopped.
  if (!workers.wait_idle(stop)) {
    grace_started = true;
    grace_deadline = deadline_after(deps.clock.steady_now(), deps.config.shutdown_grace());
    if (!workers.wait_until(deps.clock, grace_deadline)) {
      forced_stop = true;
      workers.request_stop();
      if (deps.lane != nullptr) {
        deps.lane->stop();
      }
    }
  }
  workers.join();

  if (deps.lane != nullptr) {
    if (!forced_stop) {
      deps.lane->close();
      if (!grace_started) {
        if (!deps.lane->wait_idle(stop)) {
          grace_deadline = deadline_after(deps.clock.steady_now(), deps.config.shutdown_grace());
          if (!deps.lane->wait_until(deps.clock, grace_deadline)) {
            deps.lane->stop();
          }
        }
      } else if (!deps.lane->wait_until(deps.clock, grace_deadline)) {
        deps.lane->stop();
      }
    }
    deps.lane->wait();
  }

  OnceResult out;
  out.summary = build_summary(deps);
  if (!pass_res) {
    out.status = stop.stop_requested() ? OnceStatus::kStopped : OnceStatus::kPassError;
    out.error = pass_res.error();
    return out;
  }
  if (stop.stop_requested()) {
    out.status = OnceStatus::kStopped;
    out.error = Error{.kind = ErrorKind::kCancelled, .code = 0, .message = "once stopped"};
    return out;
  }
  out.status = OnceStatus::kOk;
  return out;
}

}  // namespace tiering::agent
