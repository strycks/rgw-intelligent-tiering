// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <condition_variable>
#include <cstddef>
#include <functional>
#include <mutex>
#include <stop_token>
#include <thread>
#include <vector>

#include "tiering/clock.h"

namespace tiering::agent {

using ThreadStarter = std::function<std::jthread(std::function<void(std::stop_token)>)>;

// Spawns a thread running `fn`, using `starter` when provided.
std::jthread spawn_thread(const ThreadStarter& starter, std::function<void(std::stop_token)> fn);

// Starts a group of threads, counts how many are still running, and waits for them to exit.
class ThreadGroup {
 public:
  ThreadGroup() = default;
  ThreadGroup(const ThreadGroup&) = delete;
  ThreadGroup& operator=(const ThreadGroup&) = delete;
  ThreadGroup(ThreadGroup&&) = delete;
  ThreadGroup& operator=(ThreadGroup&&) = delete;
  ~ThreadGroup() = default;

  void reserve(std::size_t count) { threads_.reserve(count); }

  // Starts one thread running `fn`, using `starter` when provided. Rolls back the active count if
  // starting throws.
  void start(const ThreadStarter& starter, std::function<void(std::stop_token)> fn);

  // Waits until all started threads exit or `stop` is requested. Returns true when idle.
  bool wait_idle(const std::stop_token& stop);

  // Waits on `clock` until all started threads exit or `deadline` passes. Returns true when idle.
  bool wait_until(Clock& clock, SteadyTime deadline);

  // Joins and clears all started threads.
  void join();

 private:
  friend struct ThreadGroupTestPeer;
  void finish();

  std::mutex mutex_;
  std::condition_variable_any done_cv_;
  std::size_t active_ = 0;
  std::vector<std::jthread> threads_;
};

}  // namespace tiering::agent
