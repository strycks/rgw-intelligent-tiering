// SPDX-License-Identifier: LGPL-2.1-or-later
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <format>
#include <functional>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "tiering/clock.h"
#include "tiering/error.h"
#include "tiering/ingress/config.h"
#include "tiering/ingress/metrics.h"
#include "tiering/ingress/pipeline.h"
#include "tiering/ingress/process_lock.h"
#include "tiering/ingress/retry.h"
#include "tiering/ingress/socket.h"

namespace tiering::ingress {

Manager::Worker::Worker(int id_in, std::size_t event_cap, std::size_t flush_cap,
                        std::unique_ptr<BatchSink> sink_in)
    : id(id_in), events(event_cap), flush_queue(flush_cap), sink(std::move(sink_in)) {}

void Manager::WorkerTracker::add(std::size_t count) {
  const std::scoped_lock lock(mutex);
  remaining += count;
}

void Manager::WorkerTracker::mark_done() {
  {
    const std::scoped_lock lock(mutex);
    --remaining;
  }
  cv.notify_all();
}

bool Manager::WorkerTracker::wait_until(Clock& clock, SteadyTime deadline) {
  std::unique_lock lock(mutex);
  return clock.wait_until(lock, cv, deadline, {}, [this] { return remaining == 0; });
}

Manager::Manager(Config config, std::vector<std::unique_ptr<BatchSink>> sinks, Metrics& metrics,
                 Clock& clock, ManagerHooks hooks)
    : config_(std::move(config)), metrics_(metrics), clock_(clock), hooks_(std::move(hooks)) {
  if (config_.worker_shard_cnt < 1) {
    throw std::invalid_argument("worker_shard_cnt must be positive");
  }
  if (config_.event_queue_capacity < 1 || config_.flush_queue_capacity < 1) {
    throw std::invalid_argument("queue capacities must be positive");
  }
  if (static_cast<std::uint64_t>(config_.event_queue_capacity) >
          std::numeric_limits<std::size_t>::max() ||
      static_cast<std::uint64_t>(config_.flush_queue_capacity) >
          std::numeric_limits<std::size_t>::max()) {
    throw std::invalid_argument("queue capacities exceed addressable size");
  }
  if (sinks.size() != static_cast<std::size_t>(config_.worker_shard_cnt)) {
    throw std::invalid_argument("sink count must match worker_shard_cnt");
  }
  workers_.reserve(sinks.size());
  for (std::size_t i = 0; i < sinks.size(); ++i) {
    if (!sinks[i]) {
      throw std::invalid_argument("batch sink must not be null");
    }
    workers_.push_back(std::make_unique<Worker>(
        static_cast<int>(i), static_cast<std::size_t>(config_.event_queue_capacity),
        static_cast<std::size_t>(config_.flush_queue_capacity), std::move(sinks[i])));
  }
}

Manager::~Manager() { shut_down(); }

void Manager::set_process_lock(ProcessLock lock) {
  const std::scoped_lock lock_guard(state_mutex_);
  lock_ = std::move(lock);
}

void Manager::release_process_lock() noexcept {
  const std::scoped_lock lock_guard(state_mutex_);
  lock_.release();
}

Result<void> Manager::start(const std::stop_token& worker_stop) {
  std::unique_lock lock(state_mutex_);
  if (state_ != LifecycleState::kNew) {
    return fail(ErrorKind::kConflict, "ingress manager cannot start from current state");
  }

  if (!lock_.held()) {
    auto acquired = ProcessLock::acquire(config_.lock_path);
    if (!acquired) {
      return std::unexpected(acquired.error());
    }
    lock_ = *std::move(acquired);
  }

  auto sock = DatagramSocket::bind(config_.socket_path);
  if (!sock) {
    lock_.release();
    return std::unexpected(sock.error());
  }

  auto ev = EventFd::create();
  if (!ev) {
    sock->close();
    lock_.release();
    return std::unexpected(ev.error());
  }

  socket_ = *std::move(sock);
  wake_fd_ = *std::move(ev);
  receiver_done_ = false;
  worker_tracker_ = std::make_unique<WorkerTracker>(0);
  state_ = LifecycleState::kRunning;
  // Publish ready before launching workers so an immediate park (setting 0) always wins.
  metrics_.set_gauge(Metric::kReadyState, 1);

  try {
    if (worker_stop.stop_possible()) {
      external_stop_cb_ = std::make_unique<std::stop_callback<std::function<void()>>>(
          worker_stop, [this] { workers_stop_.request_stop(); });
    }

    const std::stop_token wstop = workers_stop_.get_token();
    worker_threads_.reserve(workers_.size() * 2);

    // Launch flush workers before counter workers, then the receiver. Hold state_mutex_ until all
    // thread handles are assigned so a concurrent stop() cannot race on receiver_thread_.
    for (auto& worker : workers_) {
      Worker* ptr = worker.get();
      worker_tracker_->add(1);
      try {
        worker_threads_.emplace_back([this, ptr, wstop] { run_flush_worker(*ptr, wstop); });
      } catch (...) {
        worker_tracker_->mark_done();
        throw;
      }
    }
    for (auto& worker : workers_) {
      Worker* ptr = worker.get();
      worker_tracker_->add(1);
      try {
        worker_threads_.emplace_back([this, ptr, wstop] { run_counter_worker(*ptr, wstop); });
      } catch (...) {
        worker_tracker_->mark_done();
        throw;
      }
    }

    const std::stop_token rstop = receiver_stop_.get_token();
    receiver_thread_ = std::jthread([this, rstop] { run_receiver_loop(rstop); });
  } catch (const std::system_error& err) {
    lock.unlock();
    shut_down();
    release_process_lock();
    return fail(ErrorKind::kPermanent, std::format("start ingress thread: {}", err.what()),
                err.code().value());
  }

  return {};
}

ShutdownResult Manager::stop() { return stop(config_.shutdown_grace()); }

ShutdownResult Manager::stop(std::chrono::nanoseconds grace) {
  {
    std::unique_lock lock(stop_mutex_);
    if (stop_done_) {
      return stop_result_;
    }
    if (stop_in_progress_) {
      stop_cv_.wait(lock, [this] { return stop_done_; });
      return stop_result_;
    }
    stop_in_progress_ = true;
  }

  auto finish = [&](ShutdownResult result) {
    {
      const std::scoped_lock lock(stop_mutex_);
      stop_result_ = result;
      stop_done_ = true;
    }
    stop_cv_.notify_all();
    return result;
  };

  bool needs_stop = false;
  {
    const std::scoped_lock lock(state_mutex_);
    metrics_.set_gauge(Metric::kReadyState, 0);
    if (state_ == LifecycleState::kNew) {
      state_ = LifecycleState::kStopped;
    } else if (state_ == LifecycleState::kRunning) {
      state_ = LifecycleState::kStopping;
      needs_stop = true;
      // Unlink before waking so new senders stop arriving, while keeping the fd open until the
      // receiver exits to avoid fd reuse races with poll().
      socket_.unlink_path();
      receiver_stop_.request_stop();
      if (!wake_fd_.signal()) {
        log_message("failed to signal receiver eventfd during shutdown");
      }
    }
  }

  if (!needs_stop) {
    return finish(ShutdownResult{
        .state = ShutdownState::kClean,
        .workers_joined = true,
        .drain_completed = true,
        .error = std::nullopt,
    });
  }

  const SteadyTime deadline = deadline_after(clock_.steady_now(), grace);

  // Wait for receiver to exit before closing event queues so dispatch_event never races with close.
  {
    std::unique_lock lock(receiver_done_mutex_);
    if (!receiver_done_) {
      if (hooks_.on_stop_wait_receiver) {
        hooks_.on_stop_wait_receiver();
      }
      if (!clock_.wait_until(lock, receiver_done_cv_, deadline, {},
                             [this] { return receiver_done_; })) {
        return finish(ShutdownResult{
            .state = ShutdownState::kWorkersStillActive,
            .workers_joined = false,
            .drain_completed = false,
            .error = Error{.kind = ErrorKind::kCancelled,
                           .code = 0,
                           .message = "shutdown deadline exceeded: workers still active (receiver "
                                      "thread failed to join)"},
        });
      }
    }
  }

  {
    const std::scoped_lock lock(state_mutex_);
    socket_.close();
    wake_fd_.close();
  }

  for (auto& worker : workers_) {
    worker->events.close();
  }

  if (hooks_.on_stop_wait_workers) {
    hooks_.on_stop_wait_workers();
  }
  if (worker_tracker_->wait_until(clock_, deadline)) {
    finish_stopped_cleanup();
    return finish(ShutdownResult{
        .state = ShutdownState::kClean,
        .workers_joined = true,
        .drain_completed = true,
        .error = std::nullopt,
    });
  }

  metrics_.inc(Metric::kShutdownIncomplete);
  workers_stop_.request_stop();

  const SteadyTime post_cancel_deadline =
      deadline_after(clock_.steady_now(), hooks_.post_cancel_grace);
  if (hooks_.on_stop_wait_post_cancel) {
    hooks_.on_stop_wait_post_cancel();
  }
  if (worker_tracker_->wait_until(clock_, post_cancel_deadline)) {
    finish_stopped_cleanup();
    return finish(ShutdownResult{
        .state = ShutdownState::kIncomplete,
        .workers_joined = true,
        .drain_completed = false,
        .error = Error{.kind = ErrorKind::kCancelled,
                       .code = 0,
                       .message = "shutdown incomplete: drain grace period expired and pending "
                                  "work was dropped"},
    });
  }

  update_pipeline_metrics();
  return finish(ShutdownResult{
      .state = ShutdownState::kWorkersStillActive,
      .workers_joined = false,
      .drain_completed = false,
      .error = Error{.kind = ErrorKind::kCancelled,
                     .code = 0,
                     .message = "shutdown deadline exceeded: workers still active after "
                                "cancellation"},
  });
}

void Manager::finish_stopped_cleanup() noexcept {
  if (receiver_thread_.joinable()) {
    receiver_thread_.join();
  }
  for (auto& thread : worker_threads_) {
    if (thread.joinable()) {
      thread.join();
    }
  }
  worker_threads_.clear();
  external_stop_cb_.reset();
  drain_leftover_queues();
  update_pipeline_metrics();
  const std::scoped_lock lock(state_mutex_);
  state_ = LifecycleState::kStopped;
}

void Manager::shut_down() noexcept {
  {
    const std::scoped_lock lock(state_mutex_);
    if (state_ == LifecycleState::kStopped) {
      return;
    }
    if (state_ == LifecycleState::kNew) {
      state_ = LifecycleState::kStopped;
      return;
    }
    state_ = LifecycleState::kStopping;
    metrics_.set_gauge(Metric::kReadyState, 0);
    socket_.unlink_path();
    receiver_stop_.request_stop();
    if (wake_fd_.fd() >= 0) {
      (void)wake_fd_.signal();
    }
  }

  if (receiver_thread_.joinable()) {
    receiver_thread_.join();
  }

  {
    const std::scoped_lock lock(state_mutex_);
    socket_.close();
    wake_fd_.close();
  }

  // Stop before closing the queues. Otherwise a worker that sees its queue closed first still
  // flushes, and whether pending events count as flushed or as dropped depends on timing.
  workers_stop_.request_stop();
  for (auto& worker : workers_) {
    worker->events.close();
  }

  for (auto& thread : worker_threads_) {
    if (thread.joinable()) {
      thread.join();
    }
  }
  worker_threads_.clear();
  external_stop_cb_.reset();
  drain_leftover_queues();
  update_pipeline_metrics();

  const std::scoped_lock lock(state_mutex_);
  state_ = LifecycleState::kStopped;
}

void Manager::update_pipeline_metrics() const {
  std::int64_t total_events = 0;
  std::int64_t total_frozen = 0;
  for (const auto& worker : workers_) {
    total_events += static_cast<std::int64_t>(worker->events.size());
    total_frozen += static_cast<std::int64_t>(worker->flush_queue.size());
  }
  metrics_.set_gauge(Metric::kEventQueueDepth, total_events);
  metrics_.set_gauge(Metric::kFrozenQueueDepth, total_frozen);
}

void Manager::drain_leftover_queues() noexcept {
  for (auto& worker : workers_) {
    std::uint64_t leftover_events = 0;
    while (worker->events.try_pop().has_value()) {
      leftover_events = saturating_add(leftover_events, 1);
    }
    if (leftover_events > 0) {
      metrics_.add(Metric::kShutdownDroppedDelta, leftover_events);
    }
    while (auto batch = worker->flush_queue.try_pop()) {
      discard_batch(*batch);
    }
  }
}

void Manager::log_message(std::string_view message) const {
  if (hooks_.log) {
    hooks_.log(message);
    return;
  }
  std::cerr << message << '\n';
}

}  // namespace tiering::ingress
