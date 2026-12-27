// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once
#include <atomic>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <vector>

#include "tiering/clock.h"
#include "tiering/error.h"

namespace tiering::agent {
std::string timestamp(WallTime now);

struct MetricsSnapshot {
  std::string ts;
  std::int64_t queue_len = 0;
  std::int64_t inflight = 0;
#define TIERING_AGENT_METRIC(type, field, name) type field{};
#include "tiering/agent/metrics.inc"
#undef TIERING_AGENT_METRIC
  Result<std::string> line() const;
};

struct Metrics {
#define TIERING_AGENT_METRIC(type, field, name) std::atomic<type> field = 0;
#include "tiering/agent/metrics.inc"
#undef TIERING_AGENT_METRIC
  MetricsSnapshot snapshot(WallTime now, std::int64_t queue_len, std::int64_t inflight) const;
  void inc_path(std::string_view value);
  void inc_result(std::string_view value);
  void inc_outcome(std::string_view value);

 private:
  void increment(std::string_view prefix, std::string_view value);
};

struct JobLog {
  std::string ts{};
  std::string level{};
  std::string tenant{};
  std::string bucket_instance{};
  std::uint64_t shard_version{};
  std::uint64_t shard{};
  std::string key_hex{};
  std::int64_t day{};
  std::int64_t today{};
  std::string path{};
  std::string result{};
  std::string drop_reason{};
  std::string discover_outcome{};
  std::string transition_outcome{};
  std::string target{};
  std::string blocked_reason{};
  bool revived{};
  bool hint_moved{};
  bool entry_deleted{};
  bool state_deleted{};
  std::int64_t counters_deleted{};
  std::optional<std::uint64_t> gen_before{};
  std::optional<std::uint64_t> gen_after{};
  std::optional<double> score_before{};
  std::optional<double> score_after{};
  std::optional<std::int64_t> delta{};
  std::optional<std::int64_t> k{};
  std::optional<std::int64_t> next_eval_day{};
  std::int64_t duration_ms{};
  bool lease_requeued{};
  std::optional<std::int64_t> lane_wait_ms{};
  std::string drop_detail{};
  Result<std::string> line(WallTime now) const;
};

struct DiagLog {
  std::string ts{};
  std::string level{};
  std::string component{};
  std::string op{};
  std::string oid{};
  std::string key_hex{};
  std::string error{};
  Result<std::string> line(WallTime now) const;
};

std::string job_log_level(const JobLog& job, bool delete_key_error = false);

struct DropSummary {
  std::string ts;
  std::string drop_reason;
  std::int64_t interval_ms = 0;
  std::uint64_t logged = 0;
  std::uint64_t suppressed = 0;
  Result<std::string> line() const;
};

class DropLogLimiter {
 public:
  DropLogLimiter(std::int64_t interval_ms, std::uint64_t full_per_interval, Metrics& metrics)
      : interval_ms_(interval_ms), limit_(full_per_interval), metrics_(metrics) {}

  bool allow(const std::string& reason);
  std::vector<DropSummary> flush(WallTime now);

  std::int64_t interval_ms() const { return interval_ms_; }

 private:
  std::int64_t interval_ms_;
  std::uint64_t limit_;
  Metrics& metrics_;
  std::mutex mutex_;
  // Only the worker's fixed drop reasons occur, and flush clears each interval.
  std::map<std::string, DropSummary> counts_;
};

class Logger {
 public:
  explicit Logger(std::ostream& out) : out_(out) {}

  Result<void> write(const Result<std::string>& line);

 private:
  std::ostream& out_;
  std::mutex mutex_;
};
}  // namespace tiering::agent
