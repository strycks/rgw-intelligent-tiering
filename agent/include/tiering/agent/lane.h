// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once
#include <functional>
#include <mutex>
#include <stop_token>

#include "tiering/agent/thread_group.h"
#include "tiering/agent/worker.h"
#include "tiering/bounded_queue.h"
#include "tiering/clock.h"

namespace tiering::agent {
// Bounded queue and worker pool that executes object transitions off the evaluation threads.
// Each lane thread owns its own Worker and stores. Multiple evaluation workers may submit
// concurrently through Worker::handle().
class TransitionLane {
 public:
  using Factory = std::function<WorkerResources()>;
  TransitionLane(WorkerShared& shared, const Factory& make, const WorkerHooks& hooks = {},
                 const ThreadStarter& thread_starter = {});
  ~TransitionLane();
  TransitionLane(const TransitionLane&) = delete;
  TransitionLane& operator=(const TransitionLane&) = delete;
  TransitionLane(TransitionLane&&) = delete;
  TransitionLane& operator=(TransitionLane&&) = delete;

  // Close drains accepted claims normally. Stop also cancels queued claims.
  void close();
  void stop();
  // Blocks until all lane threads exit.
  void wait();
  // Waits until all lane threads exit or `stop` is requested. Returns true when idle.
  bool wait_idle(const std::stop_token& stop);
  // Waits on `clock` until all lane threads exit or `deadline` passes. Returns true when idle.
  bool wait_until(Clock& clock, SteadyTime deadline);

 private:
  friend class Worker;

  struct Item {
    Worker::Task task;
    Worker::Claim claim;
    SteadyTime submitted;
  };

  void submit(Worker& sender, Worker::Task&& task, Worker::Claim claim,
              const std::stop_token& stop);
  bool enqueue(Item& item, const std::stop_token& stop);
  void run(Worker& worker);
  void publish();
  WorkerShared& shared_;
  BoundedQueue<Item> queue_;
  std::mutex gauge_;
  std::stop_source stop_;
  ThreadGroup threads_;
};
}  // namespace tiering::agent
