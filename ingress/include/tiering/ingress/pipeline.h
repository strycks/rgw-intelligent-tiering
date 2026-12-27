// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "tiering/access_event.h"
#include "tiering/bounded_queue.h"
#include "tiering/clock.h"
#include "tiering/error.h"
#include "tiering/identity.h"
#include "tiering/ingress/config.h"
#include "tiering/ingress/metrics.h"
#include "tiering/ingress/process_lock.h"
#include "tiering/ingress/socket.h"

namespace tiering::ingress {

struct DeltaEntry {
  std::string bucket_name;
  std::int64_t count = 0;
};

// Ordered map avoids hash-collision attacks from user-supplied object names.
using DeltaBatch = std::map<ObjectId, DeltaEntry>;

// Consumer interface called by each worker's flush thread.
// Implementations must erase entries they have already accounted for (committed or unresolved) so
// that any entries remaining on error are charged to shutdown_dropped_delta.
class BatchSink {
 public:
  virtual ~BatchSink() = default;
  virtual Result<void> flush_batch(DeltaBatch& batch, std::stop_token stop) = 0;

  // Releases pending prepared-chunk gauge entries held while the worker was parked.
  virtual void release_prepared_chunks() {}
};

enum class ShutdownState {
  kClean,
  kIncomplete,
  kWorkersStillActive,
};

struct ShutdownResult {
  ShutdownState state = ShutdownState::kClean;
  bool workers_joined = true;
  bool drain_completed = true;
  std::optional<Error> error;
};

using LogFn = std::function<void(std::string_view message)>;

// Optional hooks for deterministic tests and logging integration.
struct ManagerHooks {
  LogFn log;
  std::chrono::nanoseconds post_cancel_grace = std::chrono::milliseconds(50);
  std::function<std::uint64_t(int worker_id)> rng_seed;
  std::function<void(int worker_id, SteadyTime deadline, int attempt)> on_handoff_retry_scheduled;
  std::function<void(int worker_id)> on_handoff_success;
  std::function<void(int worker_id)> on_handoff_exhausted;
  std::function<void(int worker_id)> on_worker_parked;
  std::function<void()> on_packet_processed;
  std::function<void(int worker_id)> on_event_accepted;
  std::function<void(int worker_id)> on_event_dropped_limit;
  std::function<void()> on_stop_wait_receiver;
  std::function<void()> on_stop_wait_workers;
  std::function<void()> on_stop_wait_post_cancel;
};

struct QueuedEvent {
  ObjectId id;
  std::string bucket_name;
  std::uint32_t worker_hash = 0;
  std::uint32_t object_hash = 0;
};

// Owns the datagram receiver thread and per-worker counter and flush threads.
class Manager {
 public:
  Manager(Config config, std::vector<std::unique_ptr<BatchSink>> sinks, Metrics& metrics,
          Clock& clock, ManagerHooks hooks = {});
  ~Manager();

  Manager(const Manager&) = delete;
  Manager& operator=(const Manager&) = delete;
  Manager(Manager&&) = delete;
  Manager& operator=(Manager&&) = delete;

  void set_process_lock(ProcessLock lock);
  void release_process_lock() noexcept;

  // Transitions from kNew to kRunning. Fails if start() or stop() was already called.
  Result<void> start(const std::stop_token& worker_stop = {});

  // Stops receiver, closes event queues, drains counter and flush workers, and reports one of
  // three outcomes: clean, incomplete, or workers still active. Idempotent across concurrent
  // callers. Calling stop() before start() is terminal.
  ShutdownResult stop(std::chrono::nanoseconds grace);
  ShutdownResult stop();

  bool dispatch_event(const AccessEvent& event);
  void update_pipeline_metrics() const;

 private:
  enum class LifecycleState {
    kNew,
    kRunning,
    kStopping,
    kStopped,
  };

  struct Worker {
    Worker(int id_in, std::size_t event_cap, std::size_t flush_cap,
           std::unique_ptr<BatchSink> sink_in);

    int id;
    BoundedQueue<QueuedEvent> events;
    BoundedQueue<DeltaBatch> flush_queue;
    std::unique_ptr<BatchSink> sink;
  };

  struct WorkerTracker {
    explicit WorkerTracker(std::size_t count) : remaining(count) {}

    void add(std::size_t count);
    void mark_done();
    bool wait_until(Clock& clock, SteadyTime deadline);

    std::mutex mutex;
    std::condition_variable_any cv;
    std::size_t remaining;
  };

  void shut_down() noexcept;
  void finish_stopped_cleanup() noexcept;
  void run_receiver_loop(const std::stop_token& stop);
  void run_counter_worker(Worker& worker, const std::stop_token& stop);
  void run_flush_worker(Worker& worker, const std::stop_token& stop);
  void discard_active(const DeltaBatch& active, std::size_t active_bytes, Metric drop_metric,
                      bool exhausted_handoff) noexcept;
  void discard_batch(const DeltaBatch& batch) noexcept;
  void drain_leftover_queues() noexcept;
  void log_message(std::string_view message) const;

  Config config_;
  Metrics& metrics_;
  Clock& clock_;
  ManagerHooks hooks_;
  std::vector<std::unique_ptr<Worker>> workers_;

  std::mutex state_mutex_;
  LifecycleState state_ = LifecycleState::kNew;
  ProcessLock lock_;
  DatagramSocket socket_;
  EventFd wake_fd_;

  std::mutex stop_mutex_;
  std::condition_variable stop_cv_;
  bool stop_in_progress_ = false;
  bool stop_done_ = false;
  ShutdownResult stop_result_;

  std::mutex receiver_done_mutex_;
  std::condition_variable_any receiver_done_cv_;
  bool receiver_done_ = false;

  std::stop_source receiver_stop_;
  std::stop_source workers_stop_;
  std::unique_ptr<std::stop_callback<std::function<void()>>> external_stop_cb_;
  std::unique_ptr<WorkerTracker> worker_tracker_;

  // Thread members stay last so destructors join them before shared state is torn down.
  std::vector<std::jthread> worker_threads_;
  std::jthread receiver_thread_;
};

}  // namespace tiering::ingress
