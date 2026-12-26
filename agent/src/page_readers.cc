// SPDX-License-Identifier: LGPL-2.1-or-later
#include "page_readers.h"

#include <cstddef>
#include <expected>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tiering/agent/scheduler.h"
#include "tiering/error.h"
#include "tiering/store.h"

namespace tiering::agent {

PageReaders::PageReaders(std::vector<std::unique_ptr<ScheduleStore>> stores,
                         const SchedulerDeps::ThreadStarter& starter,
                         std::function<void(std::string_view)> on_page_published)
    : stores_(std::move(stores)), on_page_published_(std::move(on_page_published)) {
  threads_.reserve(stores_.size());
  for (const auto& store : stores_) {
    ScheduleStore* raw = store.get();
    auto entry = [this, raw](const std::stop_token& stop) { loop(raw, stop); };
    if (starter) {
      threads_.push_back(starter(std::move(entry)));
    } else {
      threads_.emplace_back(std::move(entry));
    }
  }
}

PageReaders::~PageReaders() {
  {
    const std::scoped_lock lock(mutex_);
    shutdown_ = true;
  }
  work_cv_.notify_all();
  threads_.clear();
}

void PageReaders::submit(std::shared_ptr<Batch> batch, std::size_t index, std::string oid,
                         std::size_t max_keys) {
  {
    const std::scoped_lock lock(mutex_);
    ++batch->in_flight;
    tasks_.push_back(Task{
        .batch = std::move(batch),
        .index = index,
        .oid = std::move(oid),
        .max_keys = max_keys,
    });
  }
  work_cv_.notify_one();
}

std::optional<Result<VersionedKeyPage>> PageReaders::take(Batch& batch, std::size_t index,
                                                          const std::stop_token& stop) {
  std::unique_lock lock(mutex_);
  done_cv_.wait(lock, stop, [&] { return batch.results[index].has_value(); });
  if (stop.stop_requested()) {
    return std::nullopt;
  }
  auto& slot = batch.results[index];
  if (!slot.has_value()) {
    return std::nullopt;
  }
  auto result = std::move(*slot);
  slot.reset();
  return result;
}

void PageReaders::cancel_and_drain(Batch& batch) {
  std::unique_lock lock(mutex_);
  for (auto it = tasks_.begin(); it != tasks_.end();) {
    if (it->batch.get() == &batch) {
      --batch.in_flight;
      it = tasks_.erase(it);
    } else {
      ++it;
    }
  }
  done_cv_.wait(lock, [&] { return batch.in_flight == 0; });
}

void PageReaders::loop(ScheduleStore* store, const std::stop_token& stop) {
  while (true) {
    Task task;
    {
      std::unique_lock lock(mutex_);
      // Wait with the thread's stop token so partial constructor unwind cannot deadlock.
      work_cv_.wait(lock, stop, [this] { return shutdown_ || !tasks_.empty(); });
      if ((shutdown_ || stop.stop_requested()) && tasks_.empty()) {
        return;
      }
      task = std::move(tasks_.front());
      tasks_.pop_front();
    }
    const bool cancelled = stop.stop_requested() || task.batch->stop.stop_requested();
    auto page = cancelled ? Result<VersionedKeyPage>(std::unexpected(
                                Error{ErrorKind::kCancelled, 0, "scheduler stopped"}))
                          : store->read_page(task.oid, "", task.max_keys);
    {
      const std::scoped_lock lock(mutex_);
      task.batch->results[task.index] = std::move(page);
      --task.batch->in_flight;
    }
    if (on_page_published_) {
      on_page_published_(task.oid);
    }
    done_cv_.notify_all();
  }
}

}  // namespace tiering::agent
