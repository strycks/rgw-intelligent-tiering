// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/agent/scheduler.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "page_readers.h"
#include "tiering/agent/closed_day.h"
#include "tiering/agent/job.h"
#include "tiering/agent/metrics.h"
#include "tiering/agent/reaper.h"
#include "tiering/agent/schedule_oid.h"
#include "tiering/bounded_queue.h"
#include "tiering/clock.h"
#include "tiering/error.h"
#include "tiering/rados_names.h"
#include "tiering/store.h"

namespace tiering::agent {

Scheduler::Scheduler(SchedulerDeps deps)
    : config_(std::move(deps.config)),
      day_seconds_(deps.day_seconds),
      clock_(deps.clock),
      store_(std::move(deps.store)),
      queue_(deps.queue),
      inflight_(deps.inflight),
      metrics_(deps.metrics),
      logger_(deps.logger),
      reaper_(deps.reaper),
      guard_(deps.guard) {
  if (day_seconds_ < kMinDaySeconds || day_seconds_ > kMaxDaySeconds) {
    throw std::invalid_argument("Scheduler day_seconds must be in [1, 86400]");
  }
  if (store_ == nullptr) {
    throw std::invalid_argument("Scheduler store cannot be null");
  }
  for (const auto& store : deps.scan_stores) {
    if (store == nullptr) {
      throw std::invalid_argument("Scheduler scan store cannot be null");
    }
  }
  if (!deps.scan_stores.empty()) {
    readers_ = std::make_unique<PageReaders>(std::move(deps.scan_stores), deps.thread_starter,
                                             std::move(deps.on_page_published));
  }
}

Scheduler::~Scheduler() = default;

std::size_t Scheduler::page_size() const noexcept {
  if (config_.schedule_page_size > 0) {
    return static_cast<std::size_t>(config_.schedule_page_size);
  }
  return 256;
}

std::int64_t Scheduler::now_seconds() const {
  return std::chrono::floor<std::chrono::seconds>(clock_.now().time_since_epoch()).count();
}

void Scheduler::log_diag(std::string_view level, std::string_view op, std::string_view oid,
                         std::string_view error) {
  if (logger_ == nullptr) {
    return;
  }
  DiagLog diag;
  diag.level = std::string(level);
  diag.component = "scheduler";
  diag.op = std::string(op);
  diag.oid = std::string(oid);
  diag.error = std::string(error);
  if (const auto logged = logger_->write(diag.line(clock_.now())); !logged) {
    // Diagnostic logging is best-effort.
  }
}

Result<std::vector<ScheduleOid>> Scheduler::list_due(const Selection& sel, std::int64_t max_day,
                                                     const std::stop_token& stop) {
  if (metrics_ != nullptr) {
    ++metrics_->schedule_oid_listings;
  }

  std::vector<ScheduleOid> oids;
  const auto list_result = store_->list_objects(
      [&](std::string_view oid) -> Result<void> {
        auto info = parse_schedule_oid(oid);
        if (!info) {
          if (metrics_ != nullptr) {
            ++metrics_->oid_unparsed;
          }
          return {};
        }
        if (config_.agent_shard_count > 1 &&
            info->shard % static_cast<std::uint64_t>(config_.agent_shard_count) !=
                static_cast<std::uint64_t>(config_.agent_shard_index)) {
          if (metrics_ != nullptr) {
            ++metrics_->schedule_oid_foreign;
          }
          return {};
        }
        if (reaper_ != nullptr && reaper_->pending(info->raw)) {
          return {};
        }
        if (sel.filter_day && info->day != *sel.filter_day) {
          return {};
        }
        if (info->day <= max_day) {
          oids.push_back(std::move(*info));
        }
        return {};
      },
      stop);

  if (stop.stop_requested()) {
    return fail(ErrorKind::kCancelled, "scheduler stopped");
  }
  if (!list_result) {
    if (list_result.error().kind != ErrorKind::kCancelled) {
      if (metrics_ != nullptr) {
        ++metrics_->list_error;
      }
      log_diag("error", "list_oids", "", list_result.error().message);
    }
    return std::unexpected(list_result.error());
  }

  std::sort(oids.begin(), oids.end(), [](const ScheduleOid& a, const ScheduleOid& b) {
    if (a.day != b.day) {
      return a.day < b.day;
    }
    return a.raw < b.raw;
  });
  return oids;
}

Result<void> Scheduler::push_keys(const ScheduleOid& info, const std::vector<std::string>& keys,
                                  const std::stop_token& stop) {
  for (const auto& key : keys) {
    if (stop.stop_requested()) {
      return fail(ErrorKind::kCancelled, "scheduler stopped");
    }
    Job job{
        .day = info.day,
        .bucket = info.bucket,
        .shard_version = info.shard_version,
        .shard = info.shard,
        .key = key,
    };
    if (guard_.holdoff != nullptr && guard_.holdoff->blocked(job.inflight_key())) {
      if (metrics_ != nullptr) {
        ++metrics_->holdoff_skipped;
      }
      continue;
    }

    // Reserve before waiting on breaker/limiter to prevent overlapping ownership of this key.
    auto reservation = inflight_.reserve(std::move(job));
    if (!reservation) {
      continue;
    }

    if (guard_.breaker != nullptr && !guard_.breaker->wait_closed(stop)) {
      return fail(ErrorKind::kCancelled, "scheduler stopped");
    }
    if (guard_.limiter != nullptr) {
      const auto wait = guard_.limiter->wait(stop);
      if (wait.stopped) {
        return fail(ErrorKind::kCancelled, "scheduler stopped");
      }
      if (wait.slept && metrics_ != nullptr) {
        ++metrics_->dispatch_throttled;
      }
    }

    const auto status = queue_.push(std::move(*reservation), stop);
    if (status == PushStatus::kStopped) {
      return fail(ErrorKind::kCancelled, "scheduler stopped");
    }
    if (status == PushStatus::kClosed) {
      return fail(ErrorKind::kPermanent, "job queue closed");
    }
    if (metrics_ != nullptr) {
      ++metrics_->jobs_pushed;
    }
  }
  return {};
}

Scheduler::PageOutcome Scheduler::process_first_page(const ScheduleOid& info,
                                                     const Result<VersionedKeyPage>& page,
                                                     bool use_reaper, const std::stop_token& stop) {
  if (stop.stop_requested()) {
    return {.keep_in_cache = true, .error = Error{ErrorKind::kCancelled, 0, "scheduler stopped"}};
  }
  if (!page) {
    if (page.error().kind == ErrorKind::kCancelled) {
      return {.keep_in_cache = true, .error = page.error()};
    }
    if (metrics_ != nullptr) {
      ++metrics_->list_error;
    }
    log_diag("warn", "read_page", info.raw, page.error().message);
    return {.keep_in_cache = true, .error = std::nullopt};
  }

  if (page->keys.empty() && !page->more) {
    // Sample closed_day before removing or enqueueing; the async reaper does not re-check the
    // clock, so a clock rollback can reopen the day.
    const auto current_closed = closed_day(now_seconds(), config_.close_grace_ms, day_seconds_);
    if (current_closed && info.day <= *current_closed) {
      // Version 0 means the object disappeared between listing and reading; treat it as removed
      // without issuing a conditional remove or enqueueing it to the reaper.
      if (page->version == 0) {
        if (metrics_ != nullptr) {
          ++metrics_->schedule_oid_removed;
        }
        return {.keep_in_cache = false, .error = std::nullopt};
      }

      if (use_reaper && reaper_ != nullptr) {
        const auto status = reaper_->enqueue(info.raw, page->version);
        if (status == ReapStatus::kAccepted || status == ReapStatus::kAlreadyPending) {
          return {.keep_in_cache = false, .error = std::nullopt};
        }
        // Keep the OID in cache when the reaper queue is full so a later tick retries it.
        return {.keep_in_cache = true, .error = std::nullopt};
      }

      // Remove conditionally by version so an entry inserted after our empty read is preserved.
      const auto removed = store_->remove_object_if_version(info.raw, page->version);
      if (removed) {
        if (metrics_ != nullptr) {
          ++metrics_->schedule_oid_removed;
        }
        return {.keep_in_cache = false, .error = std::nullopt};
      }
      if (removed.error().kind == ErrorKind::kConflict) {
        if (metrics_ != nullptr) {
          ++metrics_->schedule_reap_version_mismatch;
        }
        return {.keep_in_cache = true, .error = std::nullopt};
      }
      if (removed.error().kind == ErrorKind::kCancelled) {
        return {.keep_in_cache = true, .error = removed.error()};
      }
      log_diag("warn", "remove_oid", info.raw, removed.error().message);
      return {.keep_in_cache = true, .error = std::nullopt};
    }
    return {.keep_in_cache = true, .error = std::nullopt};
  }

  if (const auto pushed = push_keys(info, page->keys, stop); !pushed) {
    return {.keep_in_cache = true, .error = pushed.error()};
  }

  if (page->more) {
    const std::size_t max_keys = page_size();
    std::string start_after = page->keys.empty() ? std::string{} : page->keys.back();
    while (true) {
      if (stop.stop_requested()) {
        return {.keep_in_cache = true,
                .error = Error{ErrorKind::kCancelled, 0, "scheduler stopped"}};
      }
      const auto next = store_->read_page(info.raw, start_after, max_keys);
      if (stop.stop_requested()) {
        return {.keep_in_cache = true,
                .error = Error{ErrorKind::kCancelled, 0, "scheduler stopped"}};
      }
      if (!next) {
        if (next.error().kind == ErrorKind::kCancelled) {
          return {.keep_in_cache = true, .error = next.error()};
        }
        if (metrics_ != nullptr) {
          ++metrics_->list_error;
        }
        log_diag("warn", "read_page", info.raw, next.error().message);
        return {.keep_in_cache = true, .error = std::nullopt};
      }
      if (const auto pushed = push_keys(info, next->keys, stop); !pushed) {
        return {.keep_in_cache = true, .error = pushed.error()};
      }
      if (!next->more || next->keys.empty()) {
        break;
      }
      start_after = next->keys.back();
    }
  }

  return {.keep_in_cache = true, .error = std::nullopt};
}

Result<void> Scheduler::run_pass(const Selection& sel, const std::stop_token& stop) {
  if (stop.stop_requested()) {
    return fail(ErrorKind::kCancelled, "scheduler stopped");
  }
  if (metrics_ != nullptr) {
    ++metrics_->passes;
  }

  const auto today = day_index(now_seconds(), day_seconds_);
  if (!today) {
    log_diag("error", "day_index", "", today.error().message);
    return std::unexpected(today.error());
  }

  const std::int64_t max_day = sel.include_open_day ? *today : sel.closed_day;
  const auto oids = list_due(sel, max_day, stop);
  if (!oids) {
    return std::unexpected(oids.error());
  }

  const std::size_t max_keys = page_size();
  for (const auto& info : *oids) {
    if (stop.stop_requested()) {
      return fail(ErrorKind::kCancelled, "scheduler stopped");
    }
    const auto page = store_->read_page(info.raw, "", max_keys);
    const auto outcome = process_first_page(info, page, /*use_reaper=*/false, stop);
    if (outcome.error) {
      return std::unexpected(*outcome.error);
    }
  }
  return {};
}

Result<void> Scheduler::tick(std::int64_t closed, const std::stop_token& stop) {
  if (stop.stop_requested()) {
    return fail(ErrorKind::kCancelled, "scheduler stopped");
  }
  if (metrics_ != nullptr) {
    ++metrics_->passes;
  }

  const auto now_steady = clock_.steady_now();
  const auto relist_interval = config_.scheduler_relist_interval();
  // Relist when the cache is cold, the closed day changes (including rollback), or the relist
  // interval elapsed. Invalidate on listing error so the next tick does not scan a stale list.
  const bool relist = !due_.valid || closed != due_.closed ||
                      (relist_interval > std::chrono::milliseconds::zero() &&
                       now_steady - due_.listed_at >= relist_interval);
  if (relist) {
    auto oids = list_due(Selection{.closed_day = closed}, closed, stop);
    if (!oids) {
      due_.valid = false;
      due_.oids.clear();
      if (metrics_ != nullptr) {
        metrics_->schedule_due_oids = 0;
      }
      return std::unexpected(oids.error());
    }
    due_ = DueSet{
        .valid = true,
        .closed = closed,
        .listed_at = now_steady,
        .oids = std::move(*oids),
    };
  }

  const std::size_t count = due_.oids.size();
  if (count == 0) {
    if (metrics_ != nullptr) {
      metrics_->schedule_due_oids = 0;
    }
    return {};
  }

  const std::size_t max_keys = page_size();
  std::vector<ScheduleOid> keep;
  keep.reserve(count);
  std::optional<Error> tick_error;
  std::size_t processed = 0;

  if (!readers_) {
    for (std::size_t i = 0; i < count; ++i) {
      if (stop.stop_requested()) {
        tick_error = Error{ErrorKind::kCancelled, 0, "scheduler stopped"};
        break;
      }
      const auto page = store_->read_page(due_.oids[i].raw, "", max_keys);
      const auto outcome = process_first_page(due_.oids[i], page, /*use_reaper=*/true, stop);
      if (outcome.error) {
        tick_error = outcome.error;
        break;
      }
      if (outcome.keep_in_cache) {
        keep.push_back(std::move(due_.oids[i]));
      }
      ++processed;
    }
  } else {
    // Keep up to `window` first-page reads in flight while draining results in (day, OID) order.
    const std::size_t window = readers_->size();
    auto batch = std::make_shared<PageReaders::Batch>(count, stop);
    std::size_t next_submit = 0;
    while (!stop.stop_requested() && next_submit < count && next_submit < window) {
      readers_->submit(batch, next_submit, due_.oids[next_submit].raw, max_keys);
      ++next_submit;
    }

    for (std::size_t i = 0; i < count; ++i) {
      if (stop.stop_requested()) {
        tick_error = Error{ErrorKind::kCancelled, 0, "scheduler stopped"};
        break;
      }
      const auto page = readers_->take(*batch, i, stop);
      if (!page) {
        tick_error = Error{ErrorKind::kCancelled, 0, "scheduler stopped"};
        break;
      }
      const auto outcome = process_first_page(due_.oids[i], *page, /*use_reaper=*/true, stop);
      if (outcome.error) {
        tick_error = outcome.error;
        break;
      }
      if (outcome.keep_in_cache) {
        keep.push_back(std::move(due_.oids[i]));
      }
      ++processed;
      while (!stop.stop_requested() && next_submit < count && next_submit - processed < window) {
        readers_->submit(batch, next_submit, due_.oids[next_submit].raw, max_keys);
        ++next_submit;
      }
    }

    readers_->cancel_and_drain(*batch);
  }

  // On early exit, retain unprocessed OIDs so the next tick resumes without losing them.
  if (tick_error) {
    for (std::size_t i = processed; i < count; ++i) {
      keep.push_back(std::move(due_.oids[i]));
    }
  }
  due_.oids = std::move(keep);
  if (metrics_ != nullptr) {
    metrics_->schedule_due_oids = static_cast<std::int64_t>(due_.oids.size());
  }
  if (tick_error) {
    return std::unexpected(*tick_error);
  }
  return {};
}

Result<void> Scheduler::run(const std::stop_token& stop) {
  auto tick_interval = config_.scheduler_tick();
  if (tick_interval <= std::chrono::milliseconds::zero()) {
    tick_interval = std::chrono::seconds(60);
  }

  auto run_one = [&] {
    if (stop.stop_requested()) {
      return;
    }
    const auto closed = closed_day(now_seconds(), config_.close_grace_ms, day_seconds_);
    if (!closed) {
      log_diag("error", "day_index", "", closed.error().message);
      return;
    }
    if (const auto res = tick(*closed, stop); !res) {
      // Tick already records non-cancellation errors.
    }
  };

  auto next_tick = deadline_after(clock_.steady_now(), tick_interval);
  run_one();

  while (!stop.stop_requested()) {
    const auto now = clock_.steady_now();
    // Skip missed ticks instead of firing back-to-back after a slow pass.
    if (now >= next_tick) {
      next_tick = deadline_after(now, tick_interval);
    }
    if (!clock_.sleep_for(next_tick - now, stop)) {
      return fail(ErrorKind::kCancelled, "scheduler stopped");
    }
    next_tick = deadline_after(next_tick, tick_interval);
    run_one();
  }
  return fail(ErrorKind::kCancelled, "scheduler stopped");
}

}  // namespace tiering::agent
