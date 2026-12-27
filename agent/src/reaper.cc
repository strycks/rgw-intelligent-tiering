// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/agent/reaper.h"

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>

#include "tiering/agent/metrics.h"
#include "tiering/agent/thread_group.h"
#include "tiering/bounded_queue.h"
#include "tiering/error.h"
#include "tiering/store.h"

namespace tiering::agent {

Reaper::Reaper(ReaperOptions options)
    : stores_(std::move(options.stores)),
      limiter_(options.limiter),
      metrics_(options.metrics),
      logger_(options.logger),
      clock_(options.clock),
      thread_starter_(std::move(options.thread_starter)),
      on_item_done_(std::move(options.on_item_done)),
      queue_(options.capacity) {
  if (stores_.empty()) {
    throw std::invalid_argument("Reaper requires at least one store");
  }
  for (const auto& store : stores_) {
    if (store == nullptr) {
      throw std::invalid_argument("Reaper store cannot be null");
    }
  }
  if (logger_ != nullptr && clock_ == nullptr) {
    throw std::invalid_argument("Reaper requires a clock when logger is set");
  }
}

Reaper::~Reaper() { stop(); }

void Reaper::start(const std::stop_token& external_stop) {
  const std::scoped_lock lock(lifecycle_mutex_);
  if (started_) {
    return;
  }
  started_ = true;
  if (external_stop.stop_possible()) {
    stop_bridge_.emplace(external_stop, StopBridge{&stop_source_});
  }
  try {
    workers_.reserve(stores_.size());
    for (const auto& store : stores_) {
      ScheduleStore* raw = store.get();
      auto entry = [this, raw](const std::stop_token& /*unused*/) {
        worker(stop_source_.get_token(), raw);
      };
      workers_.push_back(spawn_thread(thread_starter_, std::move(entry)));
    }
  } catch (...) {
    stop_source_.request_stop();
    workers_.clear();
    stop_bridge_.reset();
    stop_source_ = std::stop_source{};
    started_ = false;
    throw;
  }
}

void Reaper::stop() {
  stop_source_.request_stop();
  wait();
}

void Reaper::wait() {
  const std::scoped_lock lock(lifecycle_mutex_);
  workers_.clear();
  stop_bridge_.reset();
}

ReapStatus Reaper::enqueue(std::string oid, std::uint64_t version) {
  const std::scoped_lock lock(mutex_);
  if (pending_.contains(oid)) {
    return ReapStatus::kAlreadyPending;
  }
  // Hold mutex_ across push and insert so workers and callers never observe a queued name missing
  // from pending_. Lock order is always Reaper::mutex_ -> BoundedQueue::mutex_.
  if (!queue_.try_push(Item{.oid = oid, .version = version})) {
    if (metrics_ != nullptr) {
      ++metrics_->schedule_reap_queue_full;
    }
    return ReapStatus::kFull;
  }
  pending_.insert(std::move(oid));
  if (metrics_ != nullptr) {
    ++metrics_->schedule_reap_enqueued;
    metrics_->schedule_reap_pending = static_cast<std::int64_t>(pending_.size());
  }
  return ReapStatus::kAccepted;
}

bool Reaper::pending(std::string_view oid) const {
  const std::scoped_lock lock(mutex_);
  return pending_.contains(oid);
}

std::size_t Reaper::pending_len() const {
  const std::scoped_lock lock(mutex_);
  return pending_.size();
}

void Reaper::remove_pending(const std::string& oid) {
  const std::scoped_lock lock(mutex_);
  pending_.erase(oid);
  if (metrics_ != nullptr) {
    metrics_->schedule_reap_pending = static_cast<std::int64_t>(pending_.size());
  }
}

void Reaper::worker(const std::stop_token& stop, ScheduleStore* store) {
  while (true) {
    if (stop.stop_requested()) {
      return;
    }
    auto popped = queue_.pop(stop);
    if (popped.status != PopStatus::kItem || !popped.item) {
      return;
    }
    auto item = std::move(*popped.item);
    if (stop.stop_requested()) {
      remove_pending(item.oid);
      return;
    }
    if (limiter_ != nullptr) {
      if (limiter_->wait(stop).stopped) {
        remove_pending(item.oid);
        return;
      }
    }
    auto result = store->remove_object_if_version(item.oid, item.version);
    if (result) {
      if (metrics_ != nullptr) {
        ++metrics_->schedule_oid_removed;
      }
    } else if (result.error().kind == ErrorKind::kConflict) {
      if (metrics_ != nullptr) {
        ++metrics_->schedule_reap_version_mismatch;
      }
    } else if (result.error().kind == ErrorKind::kCancelled) {
      remove_pending(item.oid);
      return;
    } else {
      // A removal error may be an unknown outcome; clearing pending lets the scheduler rediscover
      // the object on relist and safely retry if it remains.
      if (metrics_ != nullptr) {
        ++metrics_->schedule_reap_errors;
      }
      if (logger_ != nullptr) {
        DiagLog diag;
        diag.level = "warn";
        diag.component = "scheduler";
        diag.op = "remove_oid";
        diag.oid = item.oid;
        diag.error = result.error().message;
        if (const auto logged = logger_->write(diag.line(clock_->now())); !logged) {
          // Diagnostic logging is best-effort.
        }
      }
    }

    remove_pending(item.oid);
    if (on_item_done_) {
      on_item_done_(item.oid);
    }
  }
}

}  // namespace tiering::agent
