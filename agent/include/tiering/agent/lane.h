// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once
#include <functional>
#include <mutex>
#include <stop_token>
#include <thread>
#include <vector>

#include "tiering/agent/worker.h"
#include "tiering/bounded_queue.h"
#include "tiering/clock.h"

namespace tiering::agent {
class TransitionLane {
 public:
  using Factory = std::function<WorkerResources()>;
  TransitionLane(WorkerShared& shared, const Factory& make, const WorkerHooks& hooks = {});
  ~TransitionLane();
  TransitionLane(const TransitionLane&) = delete;
  TransitionLane& operator=(const TransitionLane&) = delete;
  TransitionLane(TransitionLane&&) = delete;
  TransitionLane& operator=(TransitionLane&&) = delete;

  // Close drains accepted claims normally. Stop also cancels queued claims.
  void close();
  void stop();
  void wait();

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
  std::vector<std::jthread> threads_;
};
}  // namespace tiering::agent
