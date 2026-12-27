// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/agent/lane.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <stop_token>
#include <utility>
#include <variant>

#include "tiering/agent/job.h"
#include "tiering/agent/thread_group.h"
#include "tiering/agent/worker.h"
#include "tiering/bounded_queue.h"
#include "tiering/clock.h"

namespace tiering::agent {
TransitionLane::TransitionLane(WorkerShared& shared, const Factory& make, const WorkerHooks& hooks,
                               const ThreadStarter& thread_starter)
    : shared_(shared), queue_(static_cast<std::size_t>(shared.config.transition_lane_capacity)) {
  try {
    threads_.reserve(static_cast<std::size_t>(shared.config.transition_lane_size));
    for (std::int64_t i = 0; i < shared.config.transition_lane_size; ++i) {
      auto worker = std::make_shared<Worker>(shared, make(), hooks);
      threads_.start(thread_starter,
                     [this, w = std::move(worker)](const std::stop_token& /*unused*/) { run(*w); });
    }
  } catch (...) {
    // Wake readers before the partially constructed group joins them.
    stop();
    throw;
  }
}

TransitionLane::~TransitionLane() {
  stop();
  wait();
}

void TransitionLane::close() { queue_.close(); }

void TransitionLane::stop() {
  stop_.request_stop();
  close();
}

void TransitionLane::wait() { threads_.join(); }

bool TransitionLane::wait_idle(const std::stop_token& stop) { return threads_.wait_idle(stop); }

bool TransitionLane::wait_until(Clock& clock, SteadyTime deadline) {
  return threads_.wait_until(clock, deadline);
}

void TransitionLane::publish() {
  const std::scoped_lock lock(gauge_);
  shared_.metrics.transition_lane_queued = static_cast<std::int64_t>(queue_.size());
}

void Worker::handle(InflightSet::Reservation job, TransitionLane& lane,
                    const std::stop_token& stop) {
  Task task(std::move(job), shared_.clock.steady_now());
  auto result = evaluate(task, stop);
  if (auto* claim = std::get_if<Claim>(&result)) {
    // Hand off the task and its inflight reservation so the lane thread runs execute and finish.
    lane.submit(*this, std::move(task), *claim, stop);
  } else {
    finish(task, std::get<ResultCode>(result));
  }
}

void TransitionLane::submit(Worker& sender, Worker::Task&& task, Worker::Claim claim,
                            const std::stop_token& stop) {
  Item item{std::move(task), claim, shared_.clock.steady_now()};
  if (!enqueue(item, stop)) {
    sender.finish(item.task, item.task.drop("transition_lane_canceled"));
  }
}

// BoundedQueue moves the item only on success. A refusal leaves it with the sender.
bool TransitionLane::enqueue(Item& item, const std::stop_token& stop) {
  auto result = queue_.push(std::move(item), stop);
  publish();
  return result == PushStatus::kAccepted;
}

void TransitionLane::run(Worker& worker) {
  // Always drain queued items even after stop() so every reservation runs finish() and emit().
  for (;;) {
    auto popped = queue_.pop();
    if (!popped.item) {
      return;
    }
    auto& item = *popped.item;
    publish();
    ++shared_.metrics.transition_lane_active;
    auto elapsed = shared_.clock.steady_now() - item.submitted;
    item.task.log.lane_wait_ms = std::max<std::int64_t>(
        0, std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count());
    auto result = worker.execute(item.task, item.claim, stop_.get_token());
    worker.finish(item.task, result);
    --shared_.metrics.transition_lane_active;
  }
}
}  // namespace tiering::agent
