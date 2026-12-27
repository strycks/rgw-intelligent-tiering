// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/agent/inspect.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <expected>
#include <format>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "tiering/agent/closed_day.h"
#include "tiering/agent/countersum.h"
#include "tiering/agent/job.h"
#include "tiering/agent/schedule_oid.h"
#include "tiering/error.h"
#include "tiering/go_json.h"
#include "tiering/identity.h"
#include "tiering/rados_names.h"
#include "tiering/tiering_state.h"

namespace tiering::agent {
namespace {
std::string state_json(const TieringState& s) {
  GoJson pending;
  if (s.pending) {
    const auto& p = *s.pending;
    pending = GoJson::object({{"lease_until_unix_ms", p.lease_until_unix_ms},
                              {"target", p.target},
                              {"job_id", p.job_id}});
  }
  // Inspect uses 17 significant digits even when a shorter score would round-trip.
  return std::format(
      R"({{"generation":{},"score":{:.17g},"last_eval_day":{},"next_eval_day":{},"last_cnt":{},"deleted":{},"pending":{}}})",
      s.generation, s.score, s.last_eval_day, s.next_eval_day, s.last_cnt, s.deleted,
      go_json_dump(pending).value());
}
}  // namespace

std::expected<std::string, InspectError> Inspector::inspect(const ObjectId& object,
                                                            std::span<const std::uint32_t> ids,
                                                            std::int64_t day_seconds,
                                                            std::int64_t grace_ms) const {
  const auto& [bucket, key] = object;
  auto ctl = control.read(bucket);
  if (!ctl) {
    return std::unexpected(InspectError{"read_control", ctl.error().kind == ErrorKind::kNotFound
                                                            ? "rados object not found"
                                                            : ctl.error().message});
  }
  const auto version = ctl->shard_version;
  const auto shard = object_shard_id(djb32(key), ctl->num_shards);
  auto raw = state.read(state_oid(bucket.tenant, bucket.instance, version, shard), key);
  if (!raw) {
    return std::unexpected(InspectError{"read_state", raw.error().message});
  }
  std::string encoded = "null";
  const auto& value = *raw;
  if (value) {
    auto decoded = decode_tiering_state(std::as_bytes(std::span(*value)));
    if (!decoded) {
      return std::unexpected(InspectError{"read_state", "corrupt tiering_state v1 payload"});
    }
    encoded = state_json(*decoded);
  }
  auto snap = take_snapshot(counters, ids, Job{-1, bucket, version, shard, key});
  if (!snap) {
    const auto& e = snap.error();
    std::string message =
        e.problem == SnapshotProblem::Overflow ? "counter total overflow" : "counter value invalid";
    if (e.cause) {
      message = "read counter raw " + e.oid + ": " + e.cause->message;
    }
    return std::unexpected(InspectError{"read_counter", message});
  }
  auto now = std::chrono::floor<std::chrono::seconds>(clock.now()).time_since_epoch().count();
  auto today = day_index(now, day_seconds);
  auto closed = closed_day(now, grace_ms, day_seconds);
  if (!today || !closed) {
    return std::unexpected(InspectError{"time", (!today ? today.error() : closed.error()).message});
  }
  std::vector<std::int64_t> days;
  std::string step = "list_schedule";
  auto listed = schedule.list_objects(
      [&](std::string_view oid) -> Result<void> {
        auto info = parse_schedule_oid(oid);
        if (info && info->bucket == bucket && info->shard_version == version &&
            info->shard == shard) {
          auto has = schedule.has_key(oid, key);
          if (!has) {
            step = "has_key";
            return std::unexpected(has.error());
          }
          if (*has) {
            days.push_back(info->day);
          }
        }
        return {};
      },
      {});
  if (!listed) {
    return std::unexpected(InspectError{step, listed.error().message});
  }
  std::ranges::sort(days);
  return std::format(
      R"({{"event":"inspect","tenant":{},"bucket_instance":{},"shard_version":{},"shard":{},"key_hex":"{}","state":{},"tot":{},"today":{},"closed_day":{},"schedule_days":{}}})",
      go_json_dump(bucket.tenant).value(), go_json_dump(bucket.instance).value(), version, shard,
      key_to_hex(key), encoded, snap->total, *today, *closed,
      go_json_dump(GoJson::Array(days.begin(), days.end())).value());
}
}  // namespace tiering::agent
