// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/agent/metrics.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <expected>
#include <format>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tiering/clock.h"
#include "tiering/error.h"
#include "tiering/go_json.h"

namespace tiering::agent {

std::string timestamp(WallTime now) {
  auto sec = std::chrono::floor<std::chrono::seconds>(now);
  auto text = std::format("{:%Y-%m-%dT%H:%M:%S}", sec);
  if (now != sec) {
    text += std::format(".{:09}", (now - sec).count());
    while (text.back() == '0') {
      text.pop_back();
    }
  }
  return text + "Z";
}

namespace {
template <class T>
GoJson nullable(const std::optional<T>& value) {
  return value ? GoJson(*value) : GoJson(nullptr);
}

Result<std::string> json_line(GoJson::Object fields) {
  auto result = go_json_dump(GoJson::object(std::move(fields)));
  if (result) {
    result->push_back('\n');
  }
  return result;
}
}  // namespace

MetricsSnapshot Metrics::snapshot(WallTime now, std::int64_t queue_len,
                                  std::int64_t inflight) const {
  MetricsSnapshot snap;
  snap.ts = timestamp(now);
  snap.queue_len = queue_len;
  snap.inflight = inflight;
#define TIERING_AGENT_METRIC(type, field, name) \
  snap.field = (field).load(std::memory_order_relaxed);
#include "tiering/agent/metrics.inc"
#undef TIERING_AGENT_METRIC
  return snap;
}

Result<std::string> MetricsSnapshot::line() const {
  return json_line({
      {"ts", ts},
      {"event", "metrics"},
      {"queue_len", queue_len},
      {"inflight", inflight},
#define TIERING_AGENT_METRIC(type, field, name) {name, field},
#include "tiering/agent/metrics.inc"
#undef TIERING_AGENT_METRIC
  });
}

void Metrics::increment(std::string_view prefix, std::string_view value) {
#define TIERING_AGENT_METRIC(type, field, name)                \
  if (std::string_view(name).starts_with(prefix) &&            \
      std::string_view(name).substr(prefix.size()) == value) { \
    ++(field);                                                 \
    return;                                                    \
  }
#include "tiering/agent/metrics.inc"
#undef TIERING_AGENT_METRIC
}

void Metrics::inc_path(std::string_view value) { increment("path_", value); }

void Metrics::inc_result(std::string_view value) { increment("result_", value); }

void Metrics::inc_outcome(std::string_view value) { increment("outcome_", value); }

std::string job_log_level(const JobLog& job, bool delete_key_error) {
  if (job.drop_reason == "rados_permanent" || job.transition_outcome == "UNSUPPORTED" ||
      job.transition_outcome == "INVALID_REQUEST" || job.transition_outcome == "INTERNAL_ERROR") {
    return "error";
  }
  if (job.result == "dropped" || job.blocked_reason == "unknown_storage_class" ||
      delete_key_error) {
    return "warn";
  }
  return "info";
}

Result<std::string> JobLog::line(WallTime now) const {
  return json_line({{"ts", ts.empty() ? timestamp(now) : ts},
                    {"event", "job"},
                    {"level", level.empty() ? job_log_level(*this) : level},
                    {"tenant", tenant},
                    {"bucket_instance", bucket_instance},
                    {"shard_version", shard_version},
                    {"shard", shard},
                    {"key_hex", key_hex},
                    {"day", day},
                    {"today", today},
                    {"path", path},
                    {"result", result},
                    {"drop_reason", drop_reason},
                    {"discover_outcome", discover_outcome},
                    {"transition_outcome", transition_outcome},
                    {"target", target},
                    {"blocked_reason", blocked_reason},
                    {"revived", revived},
                    {"hint_moved", hint_moved},
                    {"entry_deleted", entry_deleted},
                    {"state_deleted", state_deleted},
                    {"counters_deleted", counters_deleted},
                    {"gen_before", nullable(gen_before)},
                    {"gen_after", nullable(gen_after)},
                    {"score_before", nullable(score_before)},
                    {"score_after", nullable(score_after)},
                    {"delta", nullable(delta)},
                    {"k", nullable(k)},
                    {"next_eval_day", nullable(next_eval_day)},
                    {"duration_ms", duration_ms},
                    {"lease_requeued", lease_requeued},
                    {"lane_wait_ms", nullable(lane_wait_ms)},
                    {"drop_detail", drop_detail}});
}

Result<std::string> DiagLog::line(WallTime now) const {
  return json_line({{"ts", ts.empty() ? timestamp(now) : ts},
                    {"event", "diag"},
                    {"level", level},
                    {"component", component},
                    {"op", op},
                    {"oid", oid},
                    {"key_hex", key_hex},
                    {"error", error}});
}

Result<std::string> DropSummary::line() const {
  return json_line({{"ts", ts},
                    {"event", "drop_summary"},
                    {"level", "warn"},
                    {"drop_reason", drop_reason},
                    {"interval_ms", interval_ms},
                    {"logged", logged},
                    {"suppressed", suppressed}});
}

bool DropLogLimiter::allow(const std::string& reason) {
  const std::scoped_lock lock(mutex_);
  auto& count = counts_[reason];
  if (count.logged < limit_) {
    ++count.logged;
    return true;
  }
  ++count.suppressed;
  ++metrics_.job_log_suppressed;
  return false;
}

std::vector<DropSummary> DropLogLimiter::flush(WallTime now) {
  const std::scoped_lock lock(mutex_);
  std::vector<DropSummary> result;
  result.reserve(counts_.size());
  const auto ts = timestamp(now);
  for (const auto& [reason, count] : counts_) {
    result.push_back({ts, reason, interval_ms_, count.logged, count.suppressed});
  }
  counts_.clear();
  return result;
}

Result<void> Logger::write(const Result<std::string>& line) {
  if (!line) {
    return std::unexpected(line.error());
  }
  const std::scoped_lock lock(mutex_);
  out_.clear();
  out_ << *line;
  if (!out_.flush()) {
    return fail(ErrorKind::kPermanent, "write log");
  }
  return {};
}
}  // namespace tiering::agent
