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
#include <thread>
#include <vector>

#include "tiering/agent/dispatch.h"
#include "tiering/agent/metrics.h"
#include "tiering/bounded_queue.h"
#include "tiering/clock.h"
#include "tiering/store.h"

namespace tiering::agent {

enum class ReapStatus {
  kAccepted,
  kAlreadyPending,
  kFull,
};

struct ReaperOptions {
  using ThreadStarter = std::function<std::jthread(std::function<void(std::stop_token)>)>;

  // One store per worker thread; ownership guarantees exclusive per-thread access.
  std::vector<std::unique_ptr<ScheduleStore>> stores;
  std::size_t capacity = 0;
  Limiter* limiter = nullptr;
  Metrics* metrics = nullptr;
  Logger* logger = nullptr;
  // Required when logger is non-null, for diagnostic timestamps.
  Clock* clock = nullptr;
  // Optional thread factory for worker threads; defaults to spawning std::jthread.
  ThreadStarter thread_starter{};
  // Optional hook invoked after a removal attempt finishes and the name leaves pending.
  std::function<void(std::string_view)> on_item_done{};
};

// Removes empty closed schedule objects on background threads using a bounded in-memory queue.
// Losing queued items never loses schedule entries because the objects stay in the pool.
class Reaper {
 public:
  explicit Reaper(ReaperOptions options);
  ~Reaper();

  Reaper(const Reaper&) = delete;
  Reaper& operator=(const Reaper&) = delete;
  Reaper(Reaper&&) = delete;
  Reaper& operator=(Reaper&&) = delete;

  // Starts one thread per store. Subsequent calls are no-ops.
  void start(const std::stop_token& external_stop = {});
  // Requests stop and waits for all worker threads to exit.
  void stop();
  // Waits for all worker threads to exit after a stop has been requested.
  void wait();

  ReapStatus enqueue(std::string oid, std::uint64_t version);
  bool pending(std::string_view oid) const;
  std::size_t pending_len() const;

 private:
  struct Item {
    std::string oid;
    std::uint64_t version = 0;
  };

  struct StopBridge {
    std::stop_source* target = nullptr;
    void operator()() const noexcept { target->request_stop(); }
  };

  void worker(const std::stop_token& stop, ScheduleStore* store);
  void remove_pending(const std::string& oid);

  std::vector<std::unique_ptr<ScheduleStore>> stores_;
  Limiter* limiter_;
  Metrics* metrics_;
  Logger* logger_;
  Clock* clock_;
  ReaperOptions::ThreadStarter thread_starter_;
  std::function<void(std::string_view)> on_item_done_;

  BoundedQueue<Item> queue_;
  mutable std::mutex mutex_;
  std::set<std::string, std::less<>> pending_;

  std::mutex lifecycle_mutex_;
  bool started_ = false;
  std::stop_source stop_source_;
  std::optional<std::stop_callback<StopBridge>> stop_bridge_;
  std::vector<std::jthread> workers_;
};

}  // namespace tiering::agent
