// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "tiering/agent/scheduler.h"
#include "tiering/error.h"
#include "tiering/store.h"

namespace tiering::agent {

// Persistent worker pool that reads first pages of schedule objects, one owned store per thread.
class PageReaders {
 public:
  struct Batch {
    Batch(std::size_t count, std::stop_token tick_stop)
        : results(count), stop(std::move(tick_stop)) {}
    std::vector<std::optional<Result<VersionedKeyPage>>> results;
    std::stop_token stop;
    std::size_t in_flight = 0;
  };

  PageReaders(std::vector<std::unique_ptr<ScheduleStore>> stores,
              const SchedulerDeps::ThreadStarter& starter,
              std::function<void(std::string_view)> on_page_published);
  ~PageReaders();

  PageReaders(const PageReaders&) = delete;
  PageReaders& operator=(const PageReaders&) = delete;
  PageReaders(PageReaders&&) = delete;
  PageReaders& operator=(PageReaders&&) = delete;

  std::size_t size() const noexcept { return stores_.size(); }

  void submit(std::shared_ptr<Batch> batch, std::size_t index, std::string oid,
              std::size_t max_keys);
  // Waits until result `index` is populated or `stop` is requested.
  std::optional<Result<VersionedKeyPage>> take(Batch& batch, std::size_t index,
                                               const std::stop_token& stop);
  // Drops queued tasks for `batch` and blocks until every running read for `batch` has returned.
  void cancel_and_drain(Batch& batch);

 private:
  struct Task {
    std::shared_ptr<Batch> batch;
    std::size_t index = 0;
    std::string oid;
    std::size_t max_keys = 0;
  };

  void loop(ScheduleStore* store, const std::stop_token& stop);

  std::vector<std::unique_ptr<ScheduleStore>> stores_;
  std::function<void(std::string_view)> on_page_published_;
  std::mutex mutex_;
  std::condition_variable_any work_cv_;
  std::condition_variable_any done_cv_;
  std::deque<Task> tasks_;
  bool shutdown_ = false;
  // Declared last so already-started threads are stopped and joined before mutex_ is destroyed.
  std::vector<std::jthread> threads_;
};

}  // namespace tiering::agent
