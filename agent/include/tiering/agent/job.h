// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>

#include "tiering/bounded_queue.h"
#include "tiering/error.h"
#include "tiering/identity.h"

namespace tiering::agent {
struct Job {
  std::int64_t day = 0;
  BucketId bucket;
  std::uint64_t shard_version = 0;
  std::uint64_t shard = 0;
  std::string key;
  std::string inflight_key() const;
};

std::string new_job_id(const std::function<std::uint64_t()>& random);
std::string new_job_id();
std::string key_to_hex(std::string_view key);
Result<std::int64_t> gc_day(std::int64_t today, std::string_view inflight_key, std::int64_t after,
                            std::int64_t spread);

class InflightSet {
  struct State {
    std::mutex mutex;
    // One entry per scheduler holding a job, queued job or busy worker.
    std::set<std::string> keys;
  };

 public:
  class Reservation {
    friend class InflightSet;

   public:
    Reservation(const Reservation&) = delete;
    Reservation& operator=(const Reservation&) = delete;
    Reservation(Reservation&&) noexcept = default;
    Reservation& operator=(Reservation&&) noexcept;
    ~Reservation();

    const Job& job() const { return job_; }

   private:
    Reservation(std::shared_ptr<State> state, std::set<std::string>::iterator key, Job job)
        : state_(std::move(state)), key_(key), job_(std::move(job)) {}

    std::shared_ptr<State> state_;
    std::set<std::string>::iterator key_;
    Job job_;
  };

  std::optional<Reservation> reserve(Job job);
  std::size_t size() const;

 private:
  std::shared_ptr<State> state_ = std::make_shared<State>();
};

class JobQueue {
 public:
  explicit JobQueue(int capacity)
      : queue_(capacity > 0 ? static_cast<std::size_t>(capacity) : 64) {}

  PushStatus push(InflightSet::Reservation item, const std::stop_token& stop = {}) {
    return queue_.push(std::move(item), stop);
  }

  auto pop(const std::stop_token& stop = {}) { return queue_.pop(stop); }

  void close() { queue_.close(); }

  std::size_t size() const { return queue_.size(); }

 private:
  BoundedQueue<InflightSet::Reservation> queue_;
};
}  // namespace tiering::agent
