// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/agent/metrics.h"

#include <gtest/gtest.h>

#include <chrono>
#include <ostream>
#include <sstream>
#include <string>

#include "tiering/agent/job.h"
#include "tiering/clock.h"

namespace tiering::agent {
namespace {
using namespace std::chrono_literals;
constexpr WallTime kNow{123ms};

TEST(Metrics, MatchesGoLine) {
  Metrics m;
  ++m.jobs_done;
  m.inc_path("gc");
  m.inc_outcome("BUSY");
  m.inc_result("committed");
  m.inc_path("invalid");
  EXPECT_EQ(
      m.snapshot(kNow, 5, 2).line(),
      "{\"ts\":\"1970-01-01T00:00:00.123Z\",\"event\":\"metrics\",\"queue_len\":5,\"inflight\":2,"
      "\"p"
      "asses\":0,\"jobs_pushed\":0,\"jobs_done\":1,\"path_defer_pending\":0,\"path_k0\":0,\"path_"
      "recalc\":0,\"path_transition\":0,\"path_resume\":0,\"path_tombstone\":0,\"path_dropped\":"
      "0,\"result_committed\":1,\"result_conflict\":0,\"result_deferred\":0,\"result_dropped\":"
      "0,\"outcome_COMPLETED\":0,\"outcome_ALREADY_IN_TARGET\":0,\"outcome_STALE\":0,\"outcome"
      "_NOT_FOUND\":0,\"outcome_BUSY\":1,\"outcome_OVERLOADED\":0,\"outcome_RETRYABLE\":0,\"out"
      "come_UNKNOWN\":0,\"outcome_INVALID_REQUEST\":0,\"outcome_UNSUPPORTED\":0,\"outcome_INT"
      "ERNAL_ERROR\":0,\"outcome_SHUTTING_DOWN\":0,\"oid_unparsed\":0,\"list_error\":0,\"schedu"
      "le_oid_removed\":0,\"entry_delete_error\":0,\"rados_permanent\":0,\"path_no_data\":0,\"p"
      "ath_gc_wait\":0,\"path_gc\":1,\"path_bucket_deleted\":0,\"gc_state_deleted\":0,\"gc_coun"
      "ter_deleted\":0,\"gc_counter_conflict\":0,\"bucket_marked_deleted\":0,\"pending_cache_"
      "hit\":0,\"transition_requeued\":0,\"transition_lane_queued\":0,\"transition_lane_activ"
      "e\":0,\"schedule_oid_listings\":0,\"schedule_due_oids\":0,\"discover_rpc_calls\":0,\"bre"
      "aker_open\":0,\"breaker_opens\":0,\"breaker_rejected\":0,\"holdoff_skipped\":0,\"holdoff"
      "_entries\":0,\"holdoff_full\":0,\"dispatch_throttled\":0,\"job_log_suppressed\":0,\"sche"
      "dule_oid_foreign\":0,\"schedule_reap_enqueued\":0,\"schedule_reap_queue_full\":0,\"sch"
      "edule_reap_version_mismatch\":0,\"schedule_reap_errors\":0,\"schedule_reap_pending\":"
      "0}"
      "\n");
}

TEST(Metrics, TracksCountersAndReplacesGauges) {
  Metrics m;
  ++m.passes;
  m.inc_path("recalc");
  m.inc_result("committed");
  m.inc_outcome("COMPLETED");
  ++m.pending_cache_hit;
  ++m.transition_requeued;
  m.transition_lane_queued = 5;
  m.transition_lane_active += 2;
  --m.transition_lane_active;
  m.schedule_oid_listings += 2;
  m.schedule_due_oids = 7;
  m.schedule_due_oids = 5;
  m.discover_rpc_calls += 2;
  m.breaker_open = 1;
  m.breaker_open = 0;
  ++m.breaker_opens;
  ++m.breaker_rejected;
  ++m.holdoff_skipped;
  m.holdoff_entries = 9;
  m.holdoff_entries = 4;
  ++m.holdoff_full;
  ++m.dispatch_throttled;
  ++m.job_log_suppressed;
  ++m.schedule_oid_foreign;
  ++m.schedule_reap_enqueued;
  ++m.schedule_reap_queue_full;
  ++m.schedule_reap_version_mismatch;
  ++m.schedule_reap_errors;
  m.schedule_reap_pending = 8;
  m.schedule_reap_pending = 3;
  auto s = m.snapshot(kNow, 5, 2);
  EXPECT_EQ(s.passes, 1U);
  EXPECT_EQ(s.path_recalc, 1U);
  EXPECT_EQ(s.result_committed, 1U);
  EXPECT_EQ(s.outcome_completed, 1U);
  EXPECT_EQ(s.pending_cache_hit, 1U);
  EXPECT_EQ(s.transition_requeued, 1U);
  EXPECT_EQ(s.transition_lane_queued, 5);
  EXPECT_EQ(s.transition_lane_active, 1);
  EXPECT_EQ(s.schedule_oid_listings, 2U);
  EXPECT_EQ(s.schedule_due_oids, 5);
  EXPECT_EQ(s.discover_rpc_calls, 2U);
  EXPECT_EQ(s.breaker_open, 0);
  EXPECT_EQ(s.breaker_opens, 1U);
  EXPECT_EQ(s.breaker_rejected, 1U);
  EXPECT_EQ(s.holdoff_skipped, 1U);
  EXPECT_EQ(s.holdoff_entries, 4);
  EXPECT_EQ(s.holdoff_full, 1U);
  EXPECT_EQ(s.dispatch_throttled, 1U);
  EXPECT_EQ(s.job_log_suppressed, 1U);
  EXPECT_EQ(s.schedule_oid_foreign, 1U);
  EXPECT_EQ(s.schedule_reap_enqueued, 1U);
  EXPECT_EQ(s.schedule_reap_queue_full, 1U);
  EXPECT_EQ(s.schedule_reap_version_mismatch, 1U);
  EXPECT_EQ(s.schedule_reap_errors, 1U);
  EXPECT_EQ(s.schedule_reap_pending, 3);
}

TEST(Logs, FlushesEachLineAndRecoversAfterFailedFlush) {
  struct FailOnceBuffer final : std::stringbuf {
    int sync_calls = 0;

    int sync() override { return ++sync_calls == 1 ? -1 : 0; }
  };

  FailOnceBuffer buffer;
  std::ostream out(&buffer);
  Logger logger(out);
  EXPECT_FALSE(logger.write(std::string("first\n")));
  EXPECT_EQ(buffer.sync_calls, 1);
  EXPECT_TRUE(logger.write(std::string("second\n")));
  EXPECT_EQ(buffer.sync_calls, 2);
  EXPECT_EQ(buffer.str(), "first\nsecond\n");
}

TEST(Logs, MatchesGoJobLine) {
  JobLog j;
  j.key_hex = key_to_hex("x\xffv");
  std::ostringstream out;
  Logger logger(out);
  ASSERT_TRUE(logger.write(j.line(kNow)));
  EXPECT_EQ(
      out.str(),
      "{\"ts\":\"1970-01-01T00:00:00.123Z\",\"event\":\"job\",\"level\":\"info\",\"tenant\":\"\","
      "\"bucke"
      "t_instance\":\"\",\"shard_version\":0,\"shard\":0,\"key_hex\":\"78ff76\",\"day\":0,"
      "\"today\":0,"
      "\"path\":\"\",\"result\":\"\",\"drop_reason\":\"\",\"discover_outcome\":\"\",\"transition_"
      "outcome"
      "\":\"\",\"target\":\"\",\"blocked_reason\":\"\",\"revived\":false,\"hint_moved\":false,"
      "\"entry_d"
      "eleted\":false,\"state_deleted\":false,\"counters_deleted\":0,\"gen_before\":null,\"gen_"
      "after\":null,\"score_before\":null,\"score_after\":null,\"delta\":null,\"k\":null,\"next_e"
      "val_day\":null,\"duration_ms\":0,\"lease_requeued\":false,\"lane_wait_ms\":null,\"drop_d"
      "etail\":\"\"}"
      "\n");
}

TEST(Logs, AppliesSeverityPrecedence) {
  JobLog j;
  EXPECT_EQ(job_log_level(j), "info");
  EXPECT_EQ(job_log_level(j, true), "warn");
  j.blocked_reason = "unknown_storage_class";
  EXPECT_EQ(job_log_level(j), "warn");
  j.blocked_reason.clear();
  j.result = "dropped";
  EXPECT_EQ(job_log_level(j), "warn");
  j.drop_reason = "rados_permanent";
  EXPECT_EQ(job_log_level(j), "error");
  j.drop_reason.clear();
  for (auto outcome : {"INVALID_REQUEST", "UNSUPPORTED", "INTERNAL_ERROR"}) {
    j.transition_outcome = outcome;
    EXPECT_EQ(job_log_level(j), "error");
    auto line = j.line(kNow);
    ASSERT_TRUE(line);
    EXPECT_TRUE(line->contains(R"("level":"error")"));
  }
}

TEST(Logs, OrdersDiagnosticFields) {
  DiagLog d{"", "warn", "scheduler", "read_page", "1.tenant.b1.0.7", "", "test read error"};
  EXPECT_EQ(
      d.line({}),
      R"({"ts":"1970-01-01T00:00:00Z","event":"diag","level":"warn","component":"scheduler","op":"read_page","oid":"1.tenant.b1.0.7","key_hex":"","error":"test read error"})"
      "\n");
}

TEST(Logs, LimitsPerReasonAndFlushesSorted) {
  Metrics metrics;
  DropLogLimiter limiter(100, 2, metrics);
  EXPECT_TRUE(limiter.allow("b"));
  for (int i = 0; i < 5; ++i) {
    EXPECT_EQ(limiter.allow("a"), i < 2);
  }
  auto summaries = limiter.flush(kNow);
  ASSERT_EQ(summaries.size(), 2U);
  EXPECT_EQ(
      summaries[0].line(),
      R"({"ts":"1970-01-01T00:00:00.123Z","event":"drop_summary","level":"warn","drop_reason":"a","interval_ms":100,"logged":2,"suppressed":3})"
      "\n");
  EXPECT_EQ(summaries[1].drop_reason, "b");
  EXPECT_EQ(summaries[1].logged, 1U);
  EXPECT_EQ(summaries[1].suppressed, 0U);
  EXPECT_TRUE(limiter.flush(kNow).empty());
  EXPECT_EQ(metrics.job_log_suppressed.load(), 3U);
  DropLogLimiter silent(100, 0, metrics);
  EXPECT_FALSE(silent.allow("a"));
  EXPECT_EQ(metrics.job_log_suppressed.load(), 4U);
}
}  // namespace
}  // namespace tiering::agent
