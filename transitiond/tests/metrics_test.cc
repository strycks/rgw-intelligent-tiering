// SPDX-License-Identifier: LGPL-2.1-or-later

#include "daemon/metrics.h"

#include <gtest/gtest.h>

#include <string>

#include "daemon/index_lookup.h"
#include "tiering/transition.h"
#include "tiering/transition_protocol.h"

namespace rgw::tier::transition {

TEST(Metrics, MetricsJsonFormat) {
  Metrics m;
  m.ready.store(1);
  m.connections_accepted.store(5);
  m.discover_total.store(2);
  m.transition_total.store(3);
  m.outcome_discovered.store(2);
  m.outcome_completed.store(2);
  m.outcome_stale.store(1);
  m.completed_bytes.store(2097152);
  m.transition_duration_us_sum.store(5000000);
  m.transition_duration_us_max.store(3000000);
  m.inflight.store(0);
  m.queue_depth.store(1);
  m.busy_workers.store(1);

  std::string json = format_metrics_json(m, "2026-09-24T10:00:00Z");

  const std::string expected =
      R"({"event":"metrics","ts":"2026-09-24T10:00:00Z","ready":1,"connections_accepted":5,"requests_truncated":0,"requests_invalid":0,"response_write_failures":0,"overloaded":0,"shutting_down_replies":0,"discover_total":2,"transition_total":3,"outcome_discovered":2,"outcome_completed":2,"outcome_already_in_target":0,"outcome_stale":1,"outcome_not_found":0,"outcome_busy":0,"outcome_retryable":0,"outcome_unknown":0,"outcome_invalid_request":0,"outcome_unsupported":0,"outcome_internal_error":0,"completed_bytes":2097152,"transition_duration_us_sum":5000000,"transition_duration_us_max":3000000,"inflight":0,"queue_depth":1,"busy_workers":1,"log_records_dropped":0,"log_write_errors":0,"requests_timed_out":0,"lookup_point":0,"lookup_point_not_found":0,"lookup_fallback_absent":0,"lookup_fallback_pending":0,"lookup_fallback_mismatch":0,"lookup_fallback_error":0,"lookup_list":0,"index_lookup_us_sum":0,"index_lookup_us_max":0,"transition_precheck_us_sum":0,"transition_precheck_us_max":0,"transition_copy_us_sum":0,"transition_copy_us_max":0})";

  ASSERT_EQ(json, expected);
}

TEST(Metrics, RecordOutcomeUpdates) {
  Metrics m;
  record_outcome(m, tiering::TransitionOp::kDiscover, tiering::TransitionOutcome::kDiscovered, 0,
                 100);
  ASSERT_EQ(m.discover_total.load(), 1);
  ASSERT_EQ(m.outcome_discovered.load(), 1);

  record_outcome(m, tiering::TransitionOp::kTransition, tiering::TransitionOutcome::kCompleted,
                 1048576, 500);
  ASSERT_EQ(m.transition_total.load(), 1);
  ASSERT_EQ(m.outcome_completed.load(), 1);
  ASSERT_EQ(m.completed_bytes.load(), 1048576);
  ASSERT_EQ(m.transition_duration_us_sum.load(), 500);
  ASSERT_EQ(m.transition_duration_us_max.load(), 500);

  // Transition with larger duration updates max
  record_outcome(m, tiering::TransitionOp::kTransition, tiering::TransitionOutcome::kCompleted,
                 1048576, 800);
  ASSERT_EQ(m.transition_total.load(), 2);
  ASSERT_EQ(m.completed_bytes.load(), 2097152);
  ASSERT_EQ(m.transition_duration_us_sum.load(), 1300);
  ASSERT_EQ(m.transition_duration_us_max.load(), 800);

  // Transition with smaller duration does not lower max
  record_outcome(m, tiering::TransitionOp::kTransition, tiering::TransitionOutcome::kStale, 0, 300);
  ASSERT_EQ(m.outcome_stale.load(), 1);
  ASSERT_EQ(m.transition_duration_us_max.load(), 800);
}

TEST(Metrics, TransitionLogJsonFormat) {
  LookupTrace trace{LookupPath::Point, 1200};
  TransitionPhases phases{3000, 2000000};
  std::string log =
      format_transition_log_json(R"(job-"1")", tiering::TransitionOutcome::kCompleted, 0, 2500000,
                                 1048576, "COLD", "COLD", "row5", trace, phases);

  const std::string expected =
      R"({"event":"transition","job_id":"job-\"1\"","outcome":"COMPLETED","error_code":0,"duration_us":2500000,"size":1048576,"target":"COLD","storage_class":"COLD","decision":"row5","lookup":"point","lookup_us":1200,"precheck_us":3000,"copy_us":2000000})";

  ASSERT_EQ(log, expected);
}

TEST(Metrics, RecordsLookup) {
  Metrics m;
  // None records nothing
  record_lookup(m, {LookupPath::None, 500});
  ASSERT_EQ(m.lookup_point.load(), 0);
  ASSERT_EQ(m.index_lookup_us_sum.load(), 0);
  ASSERT_EQ(m.index_lookup_us_max.load(), 0);

  // Each path increments its own counter
  record_lookup(m, {LookupPath::Point, 100});
  ASSERT_EQ(m.lookup_point.load(), 1);
  ASSERT_EQ(m.index_lookup_us_sum.load(), 100);
  ASSERT_EQ(m.index_lookup_us_max.load(), 100);

  record_lookup(m, {LookupPath::PointNotFound, 250});
  ASSERT_EQ(m.lookup_point_not_found.load(), 1);
  ASSERT_EQ(m.index_lookup_us_sum.load(), 350);
  ASSERT_EQ(m.index_lookup_us_max.load(), 250);

  record_lookup(m, {LookupPath::FallbackAbsent, 150});
  ASSERT_EQ(m.lookup_fallback_absent.load(), 1);
  ASSERT_EQ(m.index_lookup_us_sum.load(), 500);
  ASSERT_EQ(m.index_lookup_us_max.load(), 250);

  record_lookup(m, {LookupPath::FallbackPending, 50});
  ASSERT_EQ(m.lookup_fallback_pending.load(), 1);
  ASSERT_EQ(m.index_lookup_us_sum.load(), 550);
  ASSERT_EQ(m.index_lookup_us_max.load(), 250);

  record_lookup(m, {LookupPath::FallbackMismatch, 300});
  ASSERT_EQ(m.lookup_fallback_mismatch.load(), 1);
  ASSERT_EQ(m.index_lookup_us_sum.load(), 850);
  ASSERT_EQ(m.index_lookup_us_max.load(), 300);

  record_lookup(m, {LookupPath::FallbackError, 50});
  ASSERT_EQ(m.lookup_fallback_error.load(), 1);
  ASSERT_EQ(m.index_lookup_us_sum.load(), 900);
  ASSERT_EQ(m.index_lookup_us_max.load(), 300);

  record_lookup(m, {LookupPath::List, 100});
  ASSERT_EQ(m.lookup_list.load(), 1);
  ASSERT_EQ(m.index_lookup_us_sum.load(), 1000);
  ASSERT_EQ(m.index_lookup_us_max.load(), 300);
}

TEST(Metrics, RecordsTransitionPhases) {
  Metrics m;
  // Phase 0 does not add
  record_transition_phases(m, {0, 0});
  ASSERT_EQ(m.transition_precheck_us_sum.load(), 0);
  ASSERT_EQ(m.transition_precheck_us_max.load(), 0);
  ASSERT_EQ(m.transition_copy_us_sum.load(), 0);
  ASSERT_EQ(m.transition_copy_us_max.load(), 0);

  // Call 1
  record_transition_phases(m, {1000, 5000});
  ASSERT_EQ(m.transition_precheck_us_sum.load(), 1000);
  ASSERT_EQ(m.transition_precheck_us_max.load(), 1000);
  ASSERT_EQ(m.transition_copy_us_sum.load(), 5000);
  ASSERT_EQ(m.transition_copy_us_max.load(), 5000);

  // Call 2 with larger values
  record_transition_phases(m, {3000, 8000});
  ASSERT_EQ(m.transition_precheck_us_sum.load(), 4000);
  ASSERT_EQ(m.transition_precheck_us_max.load(), 3000);
  ASSERT_EQ(m.transition_copy_us_sum.load(), 13000);
  ASSERT_EQ(m.transition_copy_us_max.load(), 8000);

  // Call 3 with smaller values (max does not decrease)
  record_transition_phases(m, {500, 2000});
  ASSERT_EQ(m.transition_precheck_us_sum.load(), 4500);
  ASSERT_EQ(m.transition_precheck_us_max.load(), 3000);
  ASSERT_EQ(m.transition_copy_us_sum.load(), 15000);
  ASSERT_EQ(m.transition_copy_us_max.load(), 8000);
}

TEST(Metrics, OrdersLookupFields) {
  Metrics m;
  m.lookup_point.store(1);
  m.lookup_point_not_found.store(2);
  m.lookup_fallback_absent.store(3);
  m.lookup_fallback_pending.store(4);
  m.lookup_fallback_mismatch.store(5);
  m.lookup_fallback_error.store(6);
  m.lookup_list.store(7);
  m.index_lookup_us_sum.store(8);
  m.index_lookup_us_max.store(9);
  m.transition_precheck_us_sum.store(10);
  m.transition_precheck_us_max.store(11);
  m.transition_copy_us_sum.store(12);
  m.transition_copy_us_max.store(13);

  std::string json = format_metrics_json(m, "2026-10-11T12:00:00Z");
  std::string suffix =
      R"(,"lookup_point":1,"lookup_point_not_found":2,"lookup_fallback_absent":3,"lookup_fallback_pending":4,"lookup_fallback_mismatch":5,"lookup_fallback_error":6,"lookup_list":7,"index_lookup_us_sum":8,"index_lookup_us_max":9,"transition_precheck_us_sum":10,"transition_precheck_us_max":11,"transition_copy_us_sum":12,"transition_copy_us_max":13})";
  ASSERT_TRUE(json.size() >= suffix.size());
  ASSERT_EQ(json.substr(json.size() - suffix.size()), suffix);
}

TEST(Metrics, EscapesDiscoverJobId) {
  LookupTrace trace{LookupPath::Point, 1500};
  std::string log = format_discover_log_json(
      R"(job-"disc"\1)", tiering::TransitionOutcome::kDiscovered, 0, 2500, trace);
  std::string expected =
      R"({"event":"discover","job_id":"job-\"disc\"\\1","outcome":"DISCOVERED","error_code":0,"duration_us":2500,"lookup":"point","lookup_us":1500})";
  ASSERT_EQ(log, expected);
}

TEST(Metrics, OmitsPostcheckFields) {
  Metrics m;
  std::string json = format_metrics_json(m, "2026-10-14T00:00:00Z");
  ASSERT_TRUE(json.find("postcheck") == std::string::npos);

  LookupTrace trace{LookupPath::Point, 1000};
  TransitionPhases phases{2000, 3000000};
  std::string log =
      format_transition_log_json("job-test", tiering::TransitionOutcome::kCompleted, 0, 3002000,
                                 1024, "COLD", "COLD", "rc_ok", trace, phases);
  ASSERT_TRUE(log.find("postcheck") == std::string::npos);

  // Field copy_us is the last field
  const std::string expected_suffix = R"("copy_us":3000000})";
  ASSERT_TRUE(log.size() >= expected_suffix.size());
  ASSERT_EQ(log.substr(log.size() - expected_suffix.size()), expected_suffix);
}

}  // namespace rgw::tier::transition
