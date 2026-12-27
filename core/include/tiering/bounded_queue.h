// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <utility>

#include "tiering/clock.h"

namespace tiering {

enum class PushStatus { kAccepted, kClosed, kStopped };

enum class PopStatus {
  kItem,
  kClosed,
  kTimeout,
  kStopped,
};

template <typename T>
struct PopResult {
  PopStatus status = PopStatus::kClosed;
  std::optional<T> item;
};

// Thread-safe FIFO queue with a fixed upper bound.
//
// `close()` rejects further pushes while allowing readers to drain queued items.
template <typename T>
class BoundedQueue {
 public:
  explicit BoundedQueue(std::size_t capacity) : capacity_(capacity) {
    if (capacity_ == 0) {
      throw std::invalid_argument("BoundedQueue capacity must be positive");
    }
  }

  ~BoundedQueue() = default;

  BoundedQueue(const BoundedQueue&) = delete;
  BoundedQueue& operator=(const BoundedQueue&) = delete;
  BoundedQueue(BoundedQueue&&) = delete;
  BoundedQueue& operator=(BoundedQueue&&) = delete;

  PushStatus push(T&& item, const std::stop_token& stop = {}) {
    std::unique_lock lock(mutex_);
    space_.wait(lock, stop, [this] { return closed_ || queue_.size() < capacity_; });
    if (stop.stop_requested()) {
      // Pass a wakeup on if cancellation raced with a pop.
      space_.notify_one();
      return PushStatus::kStopped;
    }
    if (closed_) {
      return PushStatus::kClosed;
    }
    queue_.push_back(std::move(item));
    lock.unlock();
    not_empty_.notify_one();
    return PushStatus::kAccepted;
  }

  // Non-blocking push. Returns false without moving from `item` if the queue is full or closed.
  bool try_push(T&& item) {
    {
      const std::scoped_lock lock(mutex_);
      if (closed_ || queue_.size() >= capacity_) {
        return false;
      }
      queue_.push_back(std::move(item));
    }
    not_empty_.notify_one();
    return true;
  }

  // Non-blocking copy push. Returns false if the queue is full or closed.
  bool try_push(const T& item) {
    {
      const std::scoped_lock lock(mutex_);
      if (closed_ || queue_.size() >= capacity_) {
        return false;
      }
      queue_.push_back(item);
    }
    not_empty_.notify_one();
    return true;
  }

  // Non-blocking pop. Returns std::nullopt when empty (whether open or closed).
  std::optional<T> try_pop() {
    const std::scoped_lock lock(mutex_);
    if (queue_.empty()) {
      return std::nullopt;
    }
    T item = std::move(queue_.front());
    queue_.pop_front();
    space_.notify_one();
    return item;
  }

  // Waits until an item is available, the queue is closed and drained, or `stop` is requested.
  PopResult<T> pop(const std::stop_token& stop = {}) {
    std::unique_lock lock(mutex_);
    not_empty_.wait(lock, stop, [this] { return !queue_.empty() || closed_; });
    return finish_pop(stop);
  }

  // Waits on `clock` until an item is available, the queue is closed and drained, `deadline` is
  // reached, or `stop` is requested.
  PopResult<T> pop_until(Clock& clock, SteadyTime deadline, const std::stop_token& stop = {}) {
    std::unique_lock lock(mutex_);
    if (stop.stop_requested()) {
      return {.status = PopStatus::kStopped, .item = std::nullopt};
    }
    if (queue_.empty() && !closed_) {
      clock.wait_until(lock, not_empty_, deadline, stop,
                       [this] { return !queue_.empty() || closed_; });
    }
    return finish_pop(stop);
  }

  // Closes the queue to new pushes while letting readers drain existing items.
  void close() {
    {
      const std::scoped_lock lock(mutex_);
      closed_ = true;
    }
    not_empty_.notify_all();
    space_.notify_all();
  }

  bool is_closed() const {
    const std::scoped_lock lock(mutex_);
    return closed_;
  }

  std::size_t size() const {
    const std::scoped_lock lock(mutex_);
    return queue_.size();
  }

  bool empty() const {
    const std::scoped_lock lock(mutex_);
    return queue_.empty();
  }

  std::size_t capacity() const noexcept { return capacity_; }

 private:
  PopResult<T> finish_pop(const std::stop_token& stop) {
    if (stop.stop_requested()) {
      return {.status = PopStatus::kStopped, .item = std::nullopt};
    }
    if (!queue_.empty()) {
      T item = std::move(queue_.front());
      queue_.pop_front();
      space_.notify_one();
      return {.status = PopStatus::kItem, .item = std::move(item)};
    }
    if (closed_) {
      return {.status = PopStatus::kClosed, .item = std::nullopt};
    }
    return {.status = PopStatus::kTimeout, .item = std::nullopt};
  }

  const std::size_t capacity_;
  mutable std::mutex mutex_;
  std::condition_variable_any not_empty_;
  std::condition_variable_any space_;
  std::deque<T> queue_;
  bool closed_ = false;
};

}  // namespace tiering
