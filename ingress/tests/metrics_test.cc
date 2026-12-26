// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/ingress/metrics.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <limits>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "tiering/clock.h"

namespace tiering::ingress {
namespace {

using namespace std::chrono_literals;

TEST(Metrics, FormatsAllFieldsInExactGoJsonOrder) {
  Metrics metrics;
  const WallTime now{1'700'000'000s};
  const std::string expected_json =
      R"({"received_packets":0,"valid_events":0,"invalid_truncated_packets":0,)"
      R"("worker_queue_drop":0,"active_limit_drop":0,"delta_overflow_drop":0,)"
      R"("active_keys":0,"active_identity_bytes":0,"event_queue_depth":0,)"
      R"("frozen_queue_depth":0,"handoff_retry_attempts":0,"handoff_retry_exhausted":0,)"
      R"("dropped_delta_handoff":0,"control_cache_entries":0,"control_cache_hits":0,)"
      R"("control_cache_misses":0,"control_read_attempts":0,"control_read_errors":0,)"
      R"("control_create_attempts":0,"control_create_errors":0,"control_create_eexist":0,)"
      R"("control_blocked_resharding":0,"control_invalid":0,"control_name_conflict":0,)"
      R"("control_name_repair_attempts":0,"control_name_repair_errors":0,)"
      R"("control_retry_attempts":0,"control_retry_exhausted":0,)"
      R"("dropped_deltas_blocked_bucket":0,"dropped_delta_control":0,)"
      R"("control_deleted_bucket":0,"dropped_deltas_deleted_bucket":0,)"
      R"("read_attempts":0,"read_errors":0,"read_retry_exhausted":0,)"
      R"("dropped_delta_read":0,"set_attempts":0,"set_errors":0,"set_conflicts":0,)"
      R"("set_conflict_retry_exhausted":0,"dropped_delta_conflict":0,"set_unknown":0,)"
      R"("set_unknown_applied":0,"set_unknown_not_applied":0,"set_unknown_conflict":0,)"
      R"("ghost_commits":0,"set_retry_exhausted":0,"dropped_delta_set":0,)"
      R"("pending_prepared_chunks":0,"committed_counter_delta":0,"unresolved_delta":0,)"
      R"("shutdown_dropped_delta":0,"invalid_counter_resets":0,)"
      R"("invalid_counter_delta_dropped":0,"schedule_attempts":0,"schedule_errors":0,)"
      R"("schedule_missing":0,"schedule_retry_exhausted":0,"completed_batches":0,)"
      R"("last_batch_size":0,"last_flush_duration_ms":0,"permanent_errors":0,)"
      R"("resource_errors":0,"parked_workers":0,"shutdown_incomplete":0,"ready_state":0})";

  const MetricsSnapshot snap = metrics.snapshot();
  EXPECT_EQ(snap.to_json(), expected_json);

  std::ostringstream out;
  metrics.log_summary(now, out);
  EXPECT_EQ(out.str(), "[2023-11-14T22:13:20Z] INGRESS_METRICS: " + expected_json + "\n");
}

TEST(Metrics, SaturatesCounterDeltasAndTracksSignedGauges) {
  Metrics metrics;
  constexpr std::uint64_t kMax = std::numeric_limits<std::uint64_t>::max();

  metrics.add(Metric::kDroppedDeltaHandoff, kMax - 10);
  metrics.add(Metric::kDroppedDeltaHandoff, 5);
  EXPECT_EQ(metrics.get(Metric::kDroppedDeltaHandoff), kMax - 5);

  metrics.add(Metric::kDroppedDeltaHandoff, 100);
  EXPECT_EQ(metrics.get(Metric::kDroppedDeltaHandoff), kMax);

  metrics.inc(Metric::kDroppedDeltaHandoff);
  EXPECT_EQ(metrics.get(Metric::kDroppedDeltaHandoff), kMax);

  metrics.add_gauge(Metric::kActiveKeys, 5);
  metrics.add_gauge(Metric::kActiveKeys, -8);
  EXPECT_EQ(metrics.get_gauge(Metric::kActiveKeys), -3);
  EXPECT_EQ(metrics.snapshot().get_gauge(Metric::kActiveKeys), -3);

  metrics.set_gauge(Metric::kReadyState, 1);
  EXPECT_EQ(metrics.get_gauge(Metric::kReadyState), 1);
}

TEST(Metrics, ConcurrentUpdatesNeverLoseCountsOrWrap) {
  Metrics metrics;
  constexpr int kThreads = 4;
  constexpr int kIters = 1000;
  {
    std::vector<std::jthread> threads;
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
      threads.emplace_back([&metrics] {
        for (int i = 0; i < kIters; ++i) {
          metrics.inc(Metric::kReceivedPackets);
          metrics.add(Metric::kCommittedCounterDelta, 3);
          metrics.add_gauge(Metric::kActiveKeys, 1);
        }
        for (int i = 0; i < kIters; ++i) {
          metrics.add_gauge(Metric::kActiveKeys, -1);
        }
      });
    }
  }

  EXPECT_EQ(metrics.get(Metric::kReceivedPackets), static_cast<std::uint64_t>(kThreads * kIters));
  EXPECT_EQ(metrics.get(Metric::kCommittedCounterDelta),
            static_cast<std::uint64_t>(kThreads * kIters * 3));
  EXPECT_EQ(metrics.get_gauge(Metric::kActiveKeys), 0);
}

}  // namespace
}  // namespace tiering::ingress
