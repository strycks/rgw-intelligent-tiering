// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <ostream>
#include <string>
#include <string_view>

#include "tiering/clock.h"

namespace tiering::ingress {

enum class MetricKind {
  kCounter,
  kGauge,
};

// Single list of metric identifiers, JSON names, and kinds in exact wire output order.
#define TIERING_INGRESS_METRICS(X)                                          \
  /* Packets and Events */                                                  \
  X(kReceivedPackets, "received_packets", kCounter)                         \
  X(kValidEvents, "valid_events", kCounter)                                 \
  X(kInvalidTruncatedPackets, "invalid_truncated_packets", kCounter)        \
  X(kWorkerQueueDrop, "worker_queue_drop", kCounter)                        \
  X(kActiveLimitDrop, "active_limit_drop", kCounter)                        \
  X(kDeltaOverflowDrop, "delta_overflow_drop", kCounter)                    \
  /* Memory and Queues */                                                   \
  X(kActiveKeys, "active_keys", kGauge)                                     \
  X(kActiveIdentityBytes, "active_identity_bytes", kGauge)                  \
  X(kEventQueueDepth, "event_queue_depth", kGauge)                          \
  X(kFrozenQueueDepth, "frozen_queue_depth", kGauge)                        \
  X(kHandoffRetryAttempts, "handoff_retry_attempts", kCounter)              \
  X(kHandoffRetryExhausted, "handoff_retry_exhausted", kCounter)            \
  X(kDroppedDeltaHandoff, "dropped_delta_handoff", kCounter)                \
  /* Bucket Control & Cache */                                              \
  X(kControlCacheEntries, "control_cache_entries", kGauge)                  \
  X(kControlCacheHits, "control_cache_hits", kCounter)                      \
  X(kControlCacheMisses, "control_cache_misses", kCounter)                  \
  X(kControlReadAttempts, "control_read_attempts", kCounter)                \
  X(kControlReadErrors, "control_read_errors", kCounter)                    \
  X(kControlCreateAttempts, "control_create_attempts", kCounter)            \
  X(kControlCreateErrors, "control_create_errors", kCounter)                \
  X(kControlCreateEexist, "control_create_eexist", kCounter)                \
  X(kControlBlockedResharding, "control_blocked_resharding", kCounter)      \
  X(kControlInvalid, "control_invalid", kCounter)                           \
  X(kControlNameConflict, "control_name_conflict", kCounter)                \
  X(kControlNameRepairAttempts, "control_name_repair_attempts", kCounter)   \
  X(kControlNameRepairErrors, "control_name_repair_errors", kCounter)       \
  X(kControlRetryAttempts, "control_retry_attempts", kCounter)              \
  X(kControlRetryExhausted, "control_retry_exhausted", kCounter)            \
  X(kDroppedDeltasBlockedBucket, "dropped_deltas_blocked_bucket", kCounter) \
  X(kDroppedDeltaControl, "dropped_delta_control", kCounter)                \
  X(kControlDeletedBucket, "control_deleted_bucket", kCounter)              \
  X(kDroppedDeltasDeletedBucket, "dropped_deltas_deleted_bucket", kCounter) \
  /* Counter RADOS I/O */                                                   \
  X(kReadAttempts, "read_attempts", kCounter)                               \
  X(kReadErrors, "read_errors", kCounter)                                   \
  X(kReadRetryExhausted, "read_retry_exhausted", kCounter)                  \
  X(kDroppedDeltaRead, "dropped_delta_read", kCounter)                      \
  X(kSetAttempts, "set_attempts", kCounter)                                 \
  X(kSetErrors, "set_errors", kCounter)                                     \
  X(kSetConflicts, "set_conflicts", kCounter)                               \
  X(kSetConflictRetryExhausted, "set_conflict_retry_exhausted", kCounter)   \
  X(kDroppedDeltaConflict, "dropped_delta_conflict", kCounter)              \
  X(kSetUnknown, "set_unknown", kCounter)                                   \
  X(kSetUnknownApplied, "set_unknown_applied", kCounter)                    \
  X(kSetUnknownNotApplied, "set_unknown_not_applied", kCounter)             \
  X(kSetUnknownConflict, "set_unknown_conflict", kCounter)                  \
  X(kGhostCommits, "ghost_commits", kCounter)                               \
  X(kSetRetryExhausted, "set_retry_exhausted", kCounter)                    \
  X(kDroppedDeltaSet, "dropped_delta_set", kCounter)                        \
  X(kPendingPreparedChunks, "pending_prepared_chunks", kGauge)              \
  X(kCommittedCounterDelta, "committed_counter_delta", kCounter)            \
  X(kUnresolvedDelta, "unresolved_delta", kCounter)                         \
  X(kShutdownDroppedDelta, "shutdown_dropped_delta", kCounter)              \
  X(kInvalidCounterResets, "invalid_counter_resets", kCounter)              \
  X(kInvalidCounterDeltaDropped, "invalid_counter_delta_dropped", kCounter) \
  /* Schedule Hints RADOS I/O */                                            \
  X(kScheduleAttempts, "schedule_attempts", kCounter)                       \
  X(kScheduleErrors, "schedule_errors", kCounter)                           \
  X(kScheduleMissing, "schedule_missing", kCounter)                         \
  X(kScheduleRetryExhausted, "schedule_retry_exhausted", kCounter)          \
  /* Performance and Daemon State */                                        \
  X(kCompletedBatches, "completed_batches", kCounter)                       \
  X(kLastBatchSize, "last_batch_size", kGauge)                              \
  X(kLastFlushDurationMs, "last_flush_duration_ms", kGauge)                 \
  X(kPermanentErrors, "permanent_errors", kCounter)                         \
  X(kResourceErrors, "resource_errors", kCounter)                           \
  X(kParkedWorkers, "parked_workers", kGauge)                               \
  X(kShutdownIncomplete, "shutdown_incomplete", kCounter)                   \
  X(kReadyState, "ready_state", kGauge)

enum class Metric : std::size_t {
#define TIERING_METRIC_ENUM(id, name, kind) id,
  TIERING_INGRESS_METRICS(TIERING_METRIC_ENUM)
#undef TIERING_METRIC_ENUM
      kCount
};

inline constexpr std::size_t kMetricCount = static_cast<std::size_t>(Metric::kCount);

struct MetricDescriptor {
  std::string_view name;
  MetricKind kind;
};

inline constexpr std::array<MetricDescriptor, kMetricCount> kMetricDescriptors = {{
#define TIERING_METRIC_DESC(id, name, kind) {name, MetricKind::kind},
    TIERING_INGRESS_METRICS(TIERING_METRIC_DESC)
#undef TIERING_METRIC_DESC
}};

#undef TIERING_INGRESS_METRICS

constexpr std::string_view metric_name(Metric metric) noexcept {
  return kMetricDescriptors[static_cast<std::size_t>(metric)].name;
}

constexpr MetricKind metric_kind(Metric metric) noexcept {
  return kMetricDescriptors[static_cast<std::size_t>(metric)].kind;
}

struct MetricsSnapshot {
  std::array<std::uint64_t, kMetricCount> values{};

  std::uint64_t get(Metric metric) const noexcept;
  std::int64_t get_gauge(Metric metric) const noexcept;

  // Compact JSON object preserving the exact field order in kMetricDescriptors.
  std::string to_json() const;

  // Formats `[YYYY-MM-DDTHH:MM:SSZ] INGRESS_METRICS: {...}`.
  std::string format_summary(WallTime now) const;
};

class Metrics {
 public:
  Metrics();

  void inc(Metric metric) noexcept;
  void add(Metric metric, std::uint64_t delta) noexcept;
  void add_gauge(Metric metric, std::int64_t delta) noexcept;
  void set_gauge(Metric metric, std::int64_t value) noexcept;

  std::uint64_t get(Metric metric) const noexcept;
  std::int64_t get_gauge(Metric metric) const noexcept;

  MetricsSnapshot snapshot() const noexcept;
  void log_summary(WallTime now, std::ostream& out) const;

 private:
  std::array<std::atomic<std::uint64_t>, kMetricCount> values_{};
};

}  // namespace tiering::ingress
