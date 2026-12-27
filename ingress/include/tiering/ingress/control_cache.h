// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <condition_variable>
#include <cstddef>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string_view>

#include "tiering/bucket_control.h"
#include "tiering/clock.h"
#include "tiering/error.h"
#include "tiering/identity.h"
#include "tiering/ingress/metrics.h"
#include "tiering/ingress/retry.h"
#include "tiering/store.h"

namespace tiering::ingress {

enum class ResolutionStatus {
  kReady,
  kResharding,
  kDeleted,
  kBudgetExhausted,
};

struct Resolution {
  ResolutionStatus status = ResolutionStatus::kBudgetExhausted;
  BucketControl control{};

  static Resolution ready(BucketControl ctrl) {
    return Resolution{.status = ResolutionStatus::kReady, .control = std::move(ctrl)};
  }

  static Resolution resharding() noexcept {
    return Resolution{.status = ResolutionStatus::kResharding, .control = {}};
  }

  static Resolution deleted() noexcept {
    return Resolution{.status = ResolutionStatus::kDeleted, .control = {}};
  }

  static Resolution budget_exhausted() noexcept {
    return Resolution{.status = ResolutionStatus::kBudgetExhausted, .control = {}};
  }
};

// Process-wide immutable bucket control cache shared by all flush workers.
//
// No eviction, TTL, or online invalidation is performed: ready, resharding, deleted (including
// PURGED), and corrupt records stay cached until restart. Transient and non-corrupt permanent
// errors are not cached.
//
// A store instance belongs to one thread, so callers pass their own ControlStore, RetryBudget,
// random source, and stop token. For each bucket, at most one leader executes RADOS I/O outside
// the cache mutex while followers wait with Clock::wait_until on their own budget and stop token.
class ControlCache {
 public:
  ControlCache(Clock& clock, Metrics& metrics);
  ~ControlCache() = default;

  ControlCache(const ControlCache&) = delete;
  ControlCache& operator=(const ControlCache&) = delete;
  ControlCache(ControlCache&&) = delete;
  ControlCache& operator=(ControlCache&&) = delete;

  // Resolves bucket control for `bucket`. Returns Resolution for ready, resharding, deleted
  // (including PURGED), or budget exhaustion. Returns an Error when stopping or when the worker
  // must park (corrupt records arrive as ErrorKind::kPermanent).
  Result<Resolution> resolve(ControlStore& store, const BucketId& bucket,
                             std::string_view bucket_name, RetryBudget& budget,
                             const RandomSource& rng, const std::stop_token& stop);

  std::size_t size() const;

 private:
  struct Entry {
    ResolutionStatus status = ResolutionStatus::kReady;
    std::optional<BucketControl> control;
    std::optional<Error> error;  // Set only for cached corrupt records.
  };

  struct Inflight {
    bool done = false;
    std::condition_variable_any cv;
  };

  struct ResolveOutcome {
    Result<Resolution> result;
    bool cacheable_error = false;
  };

  class InflightGuard {
   public:
    InflightGuard(ControlCache& cache, const BucketId& bucket,
                  std::shared_ptr<Inflight> flight) noexcept;
    ~InflightGuard();

    InflightGuard(const InflightGuard&) = delete;
    InflightGuard& operator=(const InflightGuard&) = delete;
    InflightGuard(InflightGuard&&) = delete;
    InflightGuard& operator=(InflightGuard&&) = delete;

    // Must be called while cache_.mutex_ is held. Removes the in-flight entry and marks the
    // flight done; notify_all() runs after unlock in complete() or the destructor.
    void finish_locked() noexcept;
    void notify() noexcept;

   private:
    ControlCache& cache_;
    BucketId bucket_;
    std::shared_ptr<Inflight> flight_;
    bool finished_ = false;
    bool notified_ = false;
  };

  enum class WaitResult {
    kCompleted,
    kBudgetExhausted,
    kCancelled,
  };

  WaitResult await_inflight(const std::shared_ptr<Inflight>& flight, RetryBudget& budget,
                            const std::stop_token& stop);

  ResolveOutcome resolve_cold(ControlStore& store, const BucketId& bucket,
                              std::string_view bucket_name, RetryBudget& budget,
                              const RandomSource& rng, const std::stop_token& stop);

  enum class ReadStatus {
    kFound,
    kMissing,
    kBudgetExhausted,
    kError,
  };

  struct ReadOutcome {
    ReadStatus status = ReadStatus::kBudgetExhausted;
    BucketControl control{};
    Error error{};
    bool cacheable_error = false;
  };

  enum class CreateStatus {
    kCreated,
    kAlreadyExists,
    kBudgetExhausted,
    kError,
  };

  struct CreateOutcome {
    CreateStatus status = CreateStatus::kBudgetExhausted;
    Error error{};
    bool cacheable_error = false;
  };

  ReadOutcome read_phase(ControlStore& store, const BucketId& bucket, std::string_view phase_name,
                         bool treat_not_found_as_missing, RetryBudget& budget,
                         const RandomSource& rng, const std::stop_token& stop);

  CreateOutcome create_phase(ControlStore& store, const BucketId& bucket,
                             const BucketControl& bootstrap, RetryBudget& budget,
                             const RandomSource& rng, const std::stop_token& stop);

  ResolveOutcome repair_name_if_needed(ControlStore& store, const BucketId& bucket,
                                       const BucketControl& ctrl,
                                       std::string_view request_bucket_name, RetryBudget& budget,
                                       const RandomSource& rng, const std::stop_token& stop);

  Result<Resolution> validate_control(const BucketControl& ctrl) const;

  Clock& clock_;
  Metrics& metrics_;

  mutable std::mutex mutex_;
  std::map<BucketId, Entry> entries_;
  std::map<BucketId, std::shared_ptr<Inflight>> inflight_;
};

}  // namespace tiering::ingress
