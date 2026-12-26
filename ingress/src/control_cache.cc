// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/ingress/control_cache.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <format>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>

#include "tiering/bucket_control.h"
#include "tiering/clock.h"
#include "tiering/error.h"
#include "tiering/identity.h"
#include "tiering/ingress/metrics.h"
#include "tiering/ingress/retry.h"
#include "tiering/rados_names.h"
#include "tiering/store.h"

namespace tiering::ingress {
namespace {

constexpr std::size_t kMaxBucketNameBytes = 1024;

Error with_phase(const Error& err, std::string_view phase) {
  return Error{
      .kind = err.kind,
      .code = err.code,
      .message = err.message,
      .phase = std::string(phase),
  };
}

Error as_permanent(const Error& err, std::string_view phase) {
  return Error{
      .kind = ErrorKind::kPermanent,
      .code = err.code,
      .message = err.message,
      .phase = std::string(phase),
  };
}

}  // namespace

ControlCache::InflightGuard::InflightGuard(ControlCache& cache, const BucketId& bucket,
                                           std::shared_ptr<Inflight> flight) noexcept
    : cache_(cache), bucket_(bucket), flight_(std::move(flight)) {}

ControlCache::InflightGuard::~InflightGuard() {
  if (!finished_) {
    const std::scoped_lock lock(cache_.mutex_);
    finish_locked();
  }
  notify();
}

void ControlCache::InflightGuard::finish_locked() noexcept {
  if (finished_) {
    return;
  }
  const auto it = cache_.inflight_.find(bucket_);
  if (it != cache_.inflight_.end() && it->second == flight_) {
    cache_.inflight_.erase(it);
  }
  flight_->done = true;
  finished_ = true;
}

void ControlCache::InflightGuard::notify() noexcept {
  if (notified_) {
    return;
  }
  notified_ = true;
  flight_->cv.notify_all();
}

ControlCache::ControlCache(Clock& clock, Metrics& metrics) : clock_(clock), metrics_(metrics) {}

std::size_t ControlCache::size() const {
  const std::scoped_lock lock(mutex_);
  return entries_.size();
}

ControlCache::WaitResult ControlCache::await_inflight(const std::shared_ptr<Inflight>& flight,
                                                      RetryBudget& budget,
                                                      const std::stop_token& stop) {
  if (!budget.can_attempt()) {
    return WaitResult::kBudgetExhausted;
  }

  const SteadyTime deadline = budget.deadline();
  std::unique_lock lock(mutex_);
  const bool completed =
      clock_.wait_until(lock, flight->cv, deadline, stop, [&flight] { return flight->done; });
  if (!completed) {
    return stop.stop_requested() ? WaitResult::kCancelled : WaitResult::kBudgetExhausted;
  }
  if (stop.stop_requested()) {
    return WaitResult::kCancelled;
  }
  if (!budget.can_attempt()) {
    return WaitResult::kBudgetExhausted;
  }
  return WaitResult::kCompleted;
}

Result<Resolution> ControlCache::resolve(ControlStore& store, const BucketId& bucket,
                                         std::string_view bucket_name, RetryBudget& budget,
                                         const RandomSource& rng, const std::stop_token& stop) {
  for (;;) {
    if (stop.stop_requested()) {
      return fail(ErrorKind::kCancelled, "context canceled");
    }

    std::shared_ptr<Inflight> existing_flight;
    std::shared_ptr<Inflight> leader_flight;
    std::optional<BucketControl> warm_control;

    {
      const std::scoped_lock lock(mutex_);
      const auto it = entries_.find(bucket);
      if (it != entries_.end()) {
        const Entry& entry = it->second;
        if (entry.error.has_value()) {
          return std::unexpected(*entry.error);
        }
        if (entry.status == ResolutionStatus::kResharding) {
          return Resolution::resharding();
        }
        if (entry.status == ResolutionStatus::kDeleted) {
          return Resolution::deleted();
        }

        // Fast path: cached name matches the request name, or incoming name is empty.
        if (bucket_name.empty() || entry.control->bucket_name == bucket_name) {
          metrics_.inc(Metric::kControlCacheHits);
          return Resolution::ready(*entry.control);
        }

        // Warm cache name mismatch: coalesce repair so only one worker updates the control object.
        if (const auto inf_it = inflight_.find(bucket); inf_it != inflight_.end()) {
          existing_flight = inf_it->second;
        } else {
          leader_flight = std::make_shared<Inflight>();
          inflight_.emplace(bucket, leader_flight);
          warm_control = *entry.control;
        }
      } else {
        if (const auto inf_it = inflight_.find(bucket); inf_it != inflight_.end()) {
          existing_flight = inf_it->second;
        } else {
          leader_flight = std::make_shared<Inflight>();
          inflight_.emplace(bucket, leader_flight);
        }
      }
    }

    if (existing_flight) {
      const WaitResult waited = await_inflight(existing_flight, budget, stop);
      if (waited == WaitResult::kCancelled) {
        return fail(ErrorKind::kCancelled, "context canceled");
      }
      if (waited == WaitResult::kBudgetExhausted) {
        return Resolution::budget_exhausted();
      }
      continue;
    }

    InflightGuard guard(*this, bucket, leader_flight);

    if (warm_control.has_value()) {
      ResolveOutcome outcome =
          repair_name_if_needed(store, bucket, *warm_control, bucket_name, budget, rng, stop);
      {
        const std::scoped_lock lock(mutex_);
        if (outcome.result && outcome.result->status == ResolutionStatus::kReady) {
          entries_[bucket] = Entry{
              .status = ResolutionStatus::kReady,
              .control = outcome.result->control,
              .error = std::nullopt,
          };
        }
        guard.finish_locked();
      }
      guard.notify();

      if (outcome.result && outcome.result->status == ResolutionStatus::kReady) {
        metrics_.inc(Metric::kControlCacheHits);
      }
      return std::move(outcome.result);
    }

    metrics_.inc(Metric::kControlCacheMisses);
    ResolveOutcome outcome = resolve_cold(store, bucket, bucket_name, budget, rng, stop);
    {
      const std::scoped_lock lock(mutex_);
      if (outcome.result) {
        if (outcome.result->status == ResolutionStatus::kReady) {
          entries_[bucket] = Entry{
              .status = ResolutionStatus::kReady,
              .control = outcome.result->control,
              .error = std::nullopt,
          };
          metrics_.set_gauge(Metric::kControlCacheEntries,
                             static_cast<std::int64_t>(entries_.size()));
        } else if (outcome.result->status == ResolutionStatus::kResharding ||
                   outcome.result->status == ResolutionStatus::kDeleted) {
          entries_[bucket] = Entry{
              .status = outcome.result->status,
              .control = std::nullopt,
              .error = std::nullopt,
          };
          metrics_.set_gauge(Metric::kControlCacheEntries,
                             static_cast<std::int64_t>(entries_.size()));
        }
      } else if (outcome.cacheable_error) {
        entries_[bucket] = Entry{
            .status = ResolutionStatus::kReady,
            .control = std::nullopt,
            .error = outcome.result.error(),
        };
        metrics_.set_gauge(Metric::kControlCacheEntries,
                           static_cast<std::int64_t>(entries_.size()));
      }
      guard.finish_locked();
    }
    guard.notify();
    return std::move(outcome.result);
  }
}

ControlCache::ReadOutcome ControlCache::read_phase(ControlStore& store, const BucketId& bucket,
                                                   std::string_view phase_name,
                                                   bool treat_not_found_as_missing,
                                                   RetryBudget& budget, const RandomSource& rng,
                                                   const std::stop_token& stop) {
  for (;;) {
    if (stop.stop_requested()) {
      return {.status = ReadStatus::kError,
              .error = Error{.kind = ErrorKind::kCancelled, .message = "context canceled"}};
    }
    if (!budget.can_attempt()) {
      return {.status = ReadStatus::kBudgetExhausted};
    }

    budget.record_attempt();
    metrics_.inc(Metric::kControlReadAttempts);

    Result<BucketControl> read_res = store.read(bucket);
    if (read_res) {
      return {.status = ReadStatus::kFound, .control = std::move(*read_res)};
    }

    const Error& err = read_res.error();
    if (treat_not_found_as_missing && err.kind == ErrorKind::kNotFound) {
      // ENOENT: transition directly to bootstrap creation without sleeping.
      return {.status = ReadStatus::kMissing};
    }

    metrics_.inc(Metric::kControlReadErrors);

    if (err.kind == ErrorKind::kInvalid) {
      return {.status = ReadStatus::kError,
              .error = as_permanent(err, phase_name),
              .cacheable_error = true};
    }
    if (err.kind != ErrorKind::kTransient) {
      return {.status = ReadStatus::kError, .error = with_phase(err, phase_name)};
    }

    if (!budget.sleep(stop, rng)) {
      if (stop.stop_requested()) {
        return {.status = ReadStatus::kError,
                .error = Error{.kind = ErrorKind::kCancelled, .message = "context canceled"}};
      }
      return {.status = ReadStatus::kBudgetExhausted};
    }
  }
}

ControlCache::CreateOutcome ControlCache::create_phase(ControlStore& store, const BucketId& bucket,
                                                       const BucketControl& bootstrap,
                                                       RetryBudget& budget, const RandomSource& rng,
                                                       const std::stop_token& stop) {
  for (;;) {
    if (stop.stop_requested()) {
      return {.status = CreateStatus::kError,
              .error = Error{.kind = ErrorKind::kCancelled, .message = "context canceled"}};
    }
    if (!budget.can_attempt()) {
      return {.status = CreateStatus::kBudgetExhausted};
    }

    budget.record_attempt();
    metrics_.inc(Metric::kControlCreateAttempts);

    const Result<void> create_res = store.create(bucket, bootstrap);
    if (create_res) {
      return {.status = CreateStatus::kCreated};
    }

    const Error& err = create_res.error();
    if (err.kind == ErrorKind::kConflict) {
      // EEXIST: another ingress created the record concurrently; read back without sleeping.
      metrics_.inc(Metric::kControlCreateEexist);
      return {.status = CreateStatus::kAlreadyExists};
    }

    metrics_.inc(Metric::kControlCreateErrors);

    if (err.kind != ErrorKind::kTransient) {
      return {.status = CreateStatus::kError, .error = with_phase(err, "control_create")};
    }

    if (!budget.sleep(stop, rng)) {
      if (stop.stop_requested()) {
        return {.status = CreateStatus::kError,
                .error = Error{.kind = ErrorKind::kCancelled, .message = "context canceled"}};
      }
      return {.status = CreateStatus::kBudgetExhausted};
    }
  }
}

ControlCache::ResolveOutcome ControlCache::resolve_cold(ControlStore& store, const BucketId& bucket,
                                                        std::string_view bucket_name,
                                                        RetryBudget& budget,
                                                        const RandomSource& rng,
                                                        const std::stop_token& stop) {
  // Phase 1: read existing control record.
  ReadOutcome read_out = read_phase(store, bucket, "control_read", true, budget, rng, stop);
  switch (read_out.status) {
    case ReadStatus::kError:
      return {.result = std::unexpected(std::move(read_out.error)),
              .cacheable_error = read_out.cacheable_error};
    case ReadStatus::kBudgetExhausted:
      return {.result = Resolution::budget_exhausted(), .cacheable_error = false};
    case ReadStatus::kFound: {
      Result<Resolution> validated = validate_control(read_out.control);
      if (!validated) {
        return {.result = std::unexpected(validated.error()), .cacheable_error = true};
      }
      if (validated->status != ResolutionStatus::kReady) {
        return {.result = std::move(validated), .cacheable_error = false};
      }
      return repair_name_if_needed(store, bucket, validated->control, bucket_name, budget, rng,
                                   stop);
    }
    case ReadStatus::kMissing:
      break;
  }

  // Phase 2: create bootstrap control record.
  const BucketControl bootstrap{
      .bucket_name = std::string(bucket_name),
      .shard_version = kBootstrapShardVersion,
      .num_shards = kBootstrapNumShards,
      .reshard_status = std::string(kControlStatusActive),
      .target_num_shards = kBootstrapTargetNumShards,
      .deleted_day = std::nullopt,
  };
  if (Result<Resolution> valid = validate_control(bootstrap); !valid) {
    return {.result = std::unexpected(valid.error()), .cacheable_error = true};
  }

  CreateOutcome create_out = create_phase(store, bucket, bootstrap, budget, rng, stop);
  switch (create_out.status) {
    case CreateStatus::kCreated:
      return {.result = Resolution::ready(bootstrap), .cacheable_error = false};
    case CreateStatus::kBudgetExhausted:
      return {.result = Resolution::budget_exhausted(), .cacheable_error = false};
    case CreateStatus::kError:
      return {.result = std::unexpected(std::move(create_out.error)),
              .cacheable_error = create_out.cacheable_error};
    case CreateStatus::kAlreadyExists:
      break;
  }

  // Phase 3: read back after EEXIST.
  ReadOutcome readback_out =
      read_phase(store, bucket, "control_readback", false, budget, rng, stop);
  switch (readback_out.status) {
    case ReadStatus::kError:
      return {.result = std::unexpected(std::move(readback_out.error)),
              .cacheable_error = readback_out.cacheable_error};
    case ReadStatus::kBudgetExhausted:
    case ReadStatus::kMissing:
      return {.result = Resolution::budget_exhausted(), .cacheable_error = false};
    case ReadStatus::kFound: {
      Result<Resolution> validated = validate_control(readback_out.control);
      if (!validated) {
        return {.result = std::unexpected(validated.error()), .cacheable_error = true};
      }
      if (validated->status != ResolutionStatus::kReady) {
        return {.result = std::move(validated), .cacheable_error = false};
      }
      return repair_name_if_needed(store, bucket, validated->control, bucket_name, budget, rng,
                                   stop);
    }
  }
  return {.result = Resolution::budget_exhausted(), .cacheable_error = false};
}

ControlCache::ResolveOutcome ControlCache::repair_name_if_needed(
    ControlStore& store, const BucketId& bucket, const BucketControl& ctrl,
    std::string_view request_bucket_name, RetryBudget& budget, const RandomSource& rng,
    const std::stop_token& stop) {
  if (request_bucket_name.empty() || ctrl.bucket_name == request_bucket_name) {
    return {.result = Resolution::ready(ctrl), .cacheable_error = false};
  }

  for (;;) {
    if (stop.stop_requested()) {
      return {.result = fail(ErrorKind::kCancelled, "context canceled"), .cacheable_error = false};
    }
    if (!budget.can_attempt()) {
      return {.result = Resolution::budget_exhausted(), .cacheable_error = false};
    }

    budget.record_attempt();
    metrics_.inc(Metric::kControlNameRepairAttempts);

    const Result<void> repair_res = store.rename(bucket, request_bucket_name);
    if (repair_res) {
      BucketControl repaired = ctrl;
      repaired.bucket_name = std::string(request_bucket_name);
      return {.result = Resolution::ready(std::move(repaired)), .cacheable_error = false};
    }

    const Error& err = repair_res.error();
    metrics_.inc(Metric::kControlNameRepairErrors);

    if (err.kind == ErrorKind::kPermanent || err.kind == ErrorKind::kNotFound) {
      metrics_.inc(Metric::kPermanentErrors);
      metrics_.set_gauge(Metric::kReadyState, 0);
      return {.result = std::unexpected(as_permanent(err, "control_name_repair")),
              .cacheable_error = false};
    }

    if (err.kind != ErrorKind::kTransient) {
      return {.result = std::unexpected(with_phase(err, "control_name_repair")),
              .cacheable_error = false};
    }

    if (!budget.sleep(stop, rng)) {
      if (stop.stop_requested()) {
        return {.result = fail(ErrorKind::kCancelled, "context canceled"),
                .cacheable_error = false};
      }
      return {.result = Resolution::budget_exhausted(), .cacheable_error = false};
    }
  }
}

Result<Resolution> ControlCache::validate_control(const BucketControl& ctrl) const {
  if (ctrl.reshard_status == kControlStatusDeleted || ctrl.reshard_status == kControlStatusPurged) {
    metrics_.inc(Metric::kControlDeletedBucket);
    return Resolution::deleted();
  }
  if (ctrl.reshard_status == kControlStatusResharding) {
    metrics_.inc(Metric::kControlBlockedResharding);
    return Resolution::resharding();
  }
  if (ctrl.reshard_status != kControlStatusActive) {
    metrics_.inc(Metric::kControlInvalid);
    return fail(ErrorKind::kPermanent,
                std::format("invalid reshard_status \"{}\"", ctrl.reshard_status), 0,
                "control_validate");
  }
  if (ctrl.num_shards < 1 || ctrl.num_shards > kMaxShardCount) {
    metrics_.inc(Metric::kControlInvalid);
    return fail(ErrorKind::kPermanent,
                std::format("num_shards {} out of bounds [1, {}]", ctrl.num_shards, kMaxShardCount),
                0, "control_validate");
  }
  if (ctrl.target_num_shards < 1 || ctrl.target_num_shards > kMaxShardCount) {
    metrics_.inc(Metric::kControlInvalid);
    return fail(ErrorKind::kPermanent,
                std::format("target_num_shards {} out of bounds [1, {}]", ctrl.target_num_shards,
                            kMaxShardCount),
                0, "control_validate");
  }
  if (ctrl.bucket_name.empty() || ctrl.bucket_name.size() > kMaxBucketNameBytes) {
    metrics_.inc(Metric::kControlInvalid);
    return fail(ErrorKind::kPermanent,
                std::format("bucket_name length {} out of bounds [1, {}]", ctrl.bucket_name.size(),
                            kMaxBucketNameBytes),
                0, "control_validate");
  }
  for (const char ch : ctrl.bucket_name) {
    const auto byte = static_cast<unsigned char>(ch);
    if (byte == 0x00 || byte == 0xFF) {
      metrics_.inc(Metric::kControlInvalid);
      return fail(ErrorKind::kPermanent,
                  std::format("bucket_name contains prohibited byte 0x{:02X}", byte), 0,
                  "control_validate");
    }
  }
  return Resolution::ready(ctrl);
}

}  // namespace tiering::ingress
