// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/agent/thread_group.h"

#include <functional>
#include <mutex>
#include <stop_token>
#include <thread>
#include <utility>

#include "tiering/clock.h"

namespace tiering::agent {

std::jthread spawn_thread(const ThreadStarter& starter, std::function<void(std::stop_token)> fn) {
  if (starter) {
    return starter(std::move(fn));
  }
  return std::jthread(std::move(fn));
}

void ThreadGroup::start(const ThreadStarter& starter, std::function<void(std::stop_token)> fn) {
  {
    const std::scoped_lock lock(mutex_);
    // Allocate before launch so a failed allocation can never join a running task.
    threads_.emplace_back();
    ++active_;
  }
  try {
    auto entry = [this, task = std::move(fn)](std::stop_token token) mutable {
      struct DoneGuard {
        ThreadGroup* group;
        explicit DoneGuard(ThreadGroup* g) : group(g) {}
        DoneGuard(const DoneGuard&) = delete;
        DoneGuard& operator=(const DoneGuard&) = delete;
        DoneGuard(DoneGuard&&) = delete;
        DoneGuard& operator=(DoneGuard&&) = delete;
        ~DoneGuard() { group->finish(); }
      } guard{this};
      task(std::move(token));
    };
    threads_.back() = spawn_thread(starter, std::move(entry));
  } catch (...) {
    threads_.pop_back();
    finish();
    throw;
  }
}

void ThreadGroup::finish() {
  {
    const std::scoped_lock lock(mutex_);
    --active_;
  }
  done_cv_.notify_all();
}

bool ThreadGroup::wait_idle(const std::stop_token& stop) {
  std::unique_lock lock(mutex_);
  done_cv_.wait(lock, stop, [this] { return active_ == 0; });
  return active_ == 0;
}

bool ThreadGroup::wait_until(Clock& clock, SteadyTime deadline) {
  std::unique_lock lock(mutex_);
  return clock.wait_until(lock, done_cv_, deadline, {}, [this] { return active_ == 0; });
}

void ThreadGroup::join() { threads_.clear(); }

}  // namespace tiering::agent
