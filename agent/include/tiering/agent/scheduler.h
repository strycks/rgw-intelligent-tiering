// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include "tiering/agent/config.h"
#include "tiering/agent/dispatch.h"
#include "tiering/agent/job.h"
#include "tiering/agent/metrics.h"
#include "tiering/agent/reaper.h"
#include "tiering/agent/schedule_oid.h"
#include "tiering/agent/thread_group.h"
#include "tiering/clock.h"
#include "tiering/error.h"
#include "tiering/store.h"

namespace tiering::agent {

// Optional dispatch guards consulted before pushing keys to the job queue. Any pointer may be null
// to disable that guard.
struct Guard {
  Limiter* limiter = nullptr;
  Breaker* breaker = nullptr;
  Holdoff* holdoff = nullptr;
};

// Day range filter for Scheduler::run_pass(). When filter_day is set, only that day is scanned.
struct Selection {
  std::int64_t closed_day = 0;
  std::optional<std::int64_t> filter_day{};
  bool include_open_day = false;
};

// Dependencies injected into Scheduler. Caller owns the referenced queue, inflight set, clock,
// metrics, logger, reaper, and guards for the lifetime of the Scheduler.
struct SchedulerDeps {
  Config config;
  std::int64_t day_seconds = 0;
  Clock& clock;
  // Owned by the scheduler thread for listing, follow-up pages, run_pass first pages, and inline
  // removals.
  std::unique_ptr<ScheduleStore> store;
  // Optional reader stores, one per persistent reader thread used by tick(). When empty, tick()
  // reads first pages directly on `store`. Ownership guarantees exclusive per-thread access.
  std::vector<std::unique_ptr<ScheduleStore>> scan_stores{};
  JobQueue& queue;
  InflightSet& inflight;
  Metrics* metrics = nullptr;
  Logger* logger = nullptr;
  Reaper* reaper = nullptr;
  Guard guard{};
  // Optional thread factory for reader threads; defaults to spawning std::jthread.
  ThreadStarter thread_starter{};
  // Optional hook invoked after a reader publishes a first page result.
  std::function<void(std::string_view)> on_page_published{};
};

class PageReaders;

// Scans the schedule pool for due objects and pushes jobs in (day, oid, key) order.
// Used from a single thread; reader threads (when scan_stores is non-empty) live as long as the
// Scheduler instance.
class Scheduler {
 public:
  explicit Scheduler(SchedulerDeps deps);
  ~Scheduler();

  Scheduler(const Scheduler&) = delete;
  Scheduler& operator=(const Scheduler&) = delete;
  Scheduler(Scheduler&&) = delete;
  Scheduler& operator=(Scheduler&&) = delete;

  // Executes one uncached scan over schedule objects matching `sel`. Does not touch the tick cache.
  Result<void> run_pass(const Selection& sel, const std::stop_token& stop = {});
  // Runs one tick for `closed`, reusing the cached due list unless missing, stale, or day changed.
  Result<void> tick(std::int64_t closed, const std::stop_token& stop = {});
  // Runs ticks periodically until `stop` is requested. Missed ticks are not made up.
  Result<void> run(const std::stop_token& stop);

  std::size_t due_count() const noexcept { return due_.oids.size(); }

  bool due_valid() const noexcept { return due_.valid; }

 private:
  struct DueSet {
    bool valid = false;
    std::int64_t closed = 0;
    SteadyTime listed_at{};
    std::vector<ScheduleOid> oids;
  };

  struct PageOutcome {
    bool keep_in_cache = true;
    std::optional<Error> error{};
  };

  Result<std::vector<ScheduleOid>> list_due(const Selection& sel, std::int64_t max_day,
                                            const std::stop_token& stop);
  Result<void> push_keys(const ScheduleOid& info, const std::vector<std::string>& keys,
                         const std::stop_token& stop);
  PageOutcome process_first_page(const ScheduleOid& info, const Result<VersionedKeyPage>& page,
                                 bool use_reaper, const std::stop_token& stop);
  void log_diag(std::string_view level, std::string_view op, std::string_view oid,
                std::string_view error);
  std::size_t page_size() const noexcept;
  std::int64_t now_seconds() const;

  Config config_;
  std::int64_t day_seconds_;
  Clock& clock_;
  std::unique_ptr<ScheduleStore> store_;
  JobQueue& queue_;
  InflightSet& inflight_;
  Metrics* metrics_;
  Logger* logger_;
  Reaper* reaper_;
  Guard guard_;
  DueSet due_;
  std::unique_ptr<PageReaders> readers_;
};

}  // namespace tiering::agent
