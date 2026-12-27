// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/agent/worker.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <utility>
#include <variant>

#include "tiering/agent/closed_day.h"
#include "tiering/agent/countersum.h"
#include "tiering/agent/job.h"
#include "tiering/agent/metrics.h"
#include "tiering/bucket_control.h"
#include "tiering/clock.h"
#include "tiering/error.h"
#include "tiering/ewma.h"
#include "tiering/go_math.h"
#include "tiering/policy.h"
#include "tiering/rados_names.h"
#include "tiering/storage_key.h"
#include "tiering/tiering_state.h"
#include "tiering/transition.h"
#include "tiering/transition_protocol.h"

namespace tiering::agent {
namespace {
auto decode(const std::string& raw) { return decode_tiering_state(std::as_bytes(std::span(raw))); }

// Valid decoded states may carry next_eval_day == -1, but every caller passes a non-negative day:
// schedule() guards next >= 0, gc_wait() uses a tombstone (next_eval_day > last_eval_day >= 0),
// today is validated, and remove_closed() rejects day < 0.
std::string entry(const Job& j, std::int64_t day) {
  return *schedule_oid(day, j.bucket.tenant, j.bucket.instance, j.shard_version, j.shard);
}
}  // namespace

Worker::Task::Task(InflightSet::Reservation reservation, SteadyTime start_time)
    : held(std::move(reservation)), start(start_time) {
  const auto& j = job();
  log.day = j.day;
  log.tenant = j.bucket.tenant;
  log.bucket_instance = j.bucket.instance;
  log.shard_version = j.shard_version;
  log.shard = j.shard;
  log.key_hex = key_to_hex(j.key);
  log.path = "dropped";
  oid = state_oid(j.bucket.tenant, j.bucket.instance, j.shard_version, j.shard);
}

Worker::ResultCode Worker::Task::drop(std::string reason) {
  log.drop_reason = std::move(reason);
  return ResultCode::Dropped;
}

std::string Worker::reason(std::string step, const Error& error) {
  if (error.kind == ErrorKind::kPermanent) {
    ++shared_.metrics.rados_permanent;
    return "rados_permanent";
  }
  return step;
}

std::int64_t Worker::day(WallTime now) const {
  return day_index(std::chrono::floor<std::chrono::seconds>(now).time_since_epoch().count(),
                   shared_.day_seconds)
      .value_or(-1);
}

std::uint64_t Worker::millis(WallTime now) {
  return static_cast<std::uint64_t>(
      std::chrono::floor<std::chrono::milliseconds>(now).time_since_epoch().count());
}

JobLog Worker::process(InflightSet::Reservation job, const std::stop_token& stop) {
  Task t(std::move(job), shared_.clock.steady_now());
  auto result = evaluate(t, stop);
  auto* claim = std::get_if<Claim>(&result);
  return finish(t, claim ? execute(t, *claim, stop) : std::get<ResultCode>(result));
}

JobLog Worker::finish(Task& t, ResultCode code) {
  auto& l = t.log;
  switch (code) {
    case ResultCode::Committed:
      l.result = "committed";
      break;
    case ResultCode::Deferred:
      l.result = "deferred";
      break;
    case ResultCode::Conflict:
      l.result = "conflict";
      break;
    case ResultCode::Dropped:
      l.result = "dropped";
      break;
  }
  const auto now = shared_.clock.now();
  l.duration_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(shared_.clock.steady_now() - t.start)
          .count();
  l.ts = timestamp(now);
  if (!l.today && !l.drop_reason.empty()) {
    l.today = std::max<std::int64_t>(0, day(now));
  }
  l.level = job_log_level(l, t.delete_error);

  auto key = t.job().inflight_key();
  // Drop stale leases before installing any replacement lease from this attempt.
  if (t.invalidate || code == ResultCode::Conflict) {
    shared_.pending.erase(key);
  }
  if (t.lease) {
    shared_.pending.put(key, *t.lease, millis(now));
  }

  ++shared_.metrics.jobs_done;
  shared_.metrics.inc_path(l.path);
  shared_.metrics.inc_result(l.result);

  // Update holdoff before release; the scheduler checks blocked() before reserve(), so a pass
  // already past blocked() can still reserve after release. Skip breaker/lane drops.
  if (code != ResultCode::Dropped) {
    shared_.holdoff.clear(key);
  } else if (l.drop_reason != "discover_breaker_open" &&
             l.drop_reason != "transition_breaker_open" &&
             l.drop_reason != "transition_lane_canceled") {
    shared_.holdoff.fail(key);
  }

  // Release the reservation before emitting so slow log output does not keep the key inflight.
  {
    auto release = std::move(t.held);
  }
  shared_.emit(l);
  return std::move(l);
}

Worker::Evaluation Worker::evaluate(Task& t, const std::stop_token& stop) {
  const auto& j = t.job();
  auto& l = t.log;
  // Reject while the breaker is open without touching RADOS or transitiond.
  if (shared_.breaker.is_open()) {
    ++shared_.metrics.breaker_rejected;
    return t.drop("discover_breaker_open");
  }

  // Reject a known incompatible control status or shard before reading state or counters.
  // A cached or in-flight control read can still predate deletion or resharding.
  auto ctl = shared_.controls.get(*stores_.control, j.bucket);
  if (!ctl) {
    return t.drop(ctl.error().kind == ErrorKind::kNotFound ? "control_missing"
                                                           : reason("control_error", ctl.error()));
  }
  if (ctl->reshard_status == kControlStatusDeleted || ctl->reshard_status == kControlStatusPurged) {
    l.path = "bucket_deleted";
    return schedule(t);
  }
  if (ctl->reshard_status != kControlStatusActive) {
    return t.drop("control_resharding");
  }
  if (j.shard_version != ctl->shard_version) {
    return t.drop("stale_shard_version");
  }
  if (j.shard >= ctl->num_shards) {
    return t.drop("bad_shard");
  }
  if (object_shard_id(djb32(j.key), ctl->num_shards) != j.shard) {
    return t.drop("shard_mismatch");
  }
  t.bucket_name = ctl->bucket_name;

  auto now = shared_.clock.now();
  if (shared_.pending.get(j.inflight_key(), millis(now))) {
    l.today = std::max<std::int64_t>(day(now), 0);
    l.path = "defer_pending";
    ++shared_.metrics.pending_cache_hit;
    return ResultCode::Deferred;
  }

  // Read state before counters: pairing a newer state with older counters could lose accesses, and
  // taking the snapshot before discover lets GC compare-delete the exact bytes observed here.
  auto raw = stores_.state->read(t.oid, j.key);
  if (!raw) {
    return t.drop(reason("state_read", raw.error()));
  }
  auto& st = t.state;
  auto pending = [&](WallTime time) {
    if (st.pending && day(time) >= st.last_eval_day &&
        millis(time) < st.pending->lease_until_unix_ms) {
      l.today = day(time);
      l.path = "defer_pending";
      t.lease = st.pending->lease_until_unix_ms;
      return true;
    }
    return false;
  };
  auto& bytes = *raw;
  if (bytes) {
    t.raw = std::move(*bytes);
    auto decoded = decode(t.raw);
    if (!decoded) {
      return t.drop("state_corrupt");
    }
    st = std::move(*decoded);
    l.gen_before = st.generation;
    l.score_before = st.score;
    // Skip counter reads when an active lease already defers the key.
    if (st.pending && pending(shared_.clock.now())) {
      return ResultCode::Deferred;
    }
  }

  auto snap = take_snapshot(*stores_.counters, shared_.ingress_ids, j);
  if (!snap) {
    auto& e = snap.error();
    if (e.problem == SnapshotProblem::Overflow) {
      return t.drop("overflow");
    }
    return t.drop(e.cause ? reason("counter", *e.cause) : "counter");
  }
  t.total = snap->total;

  // Read the clock after I/O so day checks reflect time elapsed during the reads.
  now = shared_.clock.now();
  if (day(now) < st.last_eval_day) {
    return t.drop("clock_regression");
  }
  l.today = day(now);

  // Decoded state always has generation >= 1, so generation == 0 means no state record exists.
  if (!st.generation && !t.total) {
    l.path = "no_data";
    return schedule(t);
  }
  if (pending(now)) {
    return ResultCode::Deferred;
  }
  if (st.pending) {
    l.path = "resume";
    l.target = st.pending->target;
  } else if (st.deleted) {
    if (t.total <= st.last_cnt) {
      // Manual eval (day < 0) never deletes counters or state.
      if (j.day < 0 || l.today < st.next_eval_day) {
        return gc_wait(t);
      }
      if (t.total == st.last_cnt) {
        return collect(t, *snap);
      }
    }
  } else if (st.generation && l.today == st.last_eval_day) {
    l.path = "k0";
    return schedule(t, st.next_eval_day, t.total > st.last_cnt);
  }
  return discover(t, *snap, stop);
}

bool Worker::accepts(const TransitionRequest& request, const TransitionResponse& response) {
  return response.job_id == request.job_id ||
         (response.job_id.empty() && (response.outcome == TransitionOutcome::kOverloaded ||
                                      response.outcome == TransitionOutcome::kShuttingDown));
}

Worker::Evaluation Worker::discover(Task& t, const Snapshot& snap, const std::stop_token& stop) {
  if (shared_.breaker.is_open()) {
    ++shared_.metrics.breaker_rejected;
    return t.drop("discover_breaker_open");
  }
  auto& l = t.log;
  const auto& j = t.job();
  TransitionRequest request{
      new_job_id(stores_.random), {j.bucket, j.key}, t.bucket_name, {}, std::nullopt};
  if (stop.stop_requested()) {
    return t.drop("discover_rpc");
  }
  ++shared_.metrics.discover_rpc_calls;
  auto reply = shared_.client.discover(request, shared_.config.discover_rpc_timeout(), stop);
  if (!reply || !accepts(request, *reply)) {
    // A local cancellation on shutdown gives no evidence about daemon health.
    if (reply || reply.error().kind != ErrorKind::kCancelled) {
      shared_.breaker.record_failure();
    }
    if (reply) {
      l.drop_detail = "response_mismatch outcome=" + transition_outcome_name(reply->outcome) +
                      " job_id_empty=" + (reply->job_id.empty() ? "true" : "false");
    } else {
      l.drop_detail = reply.error().message.substr(0, 200);
      while (!is_valid_utf8(l.drop_detail)) {
        l.drop_detail.pop_back();
      }
    }
    return t.drop("discover_rpc");
  }

  auto out = reply->outcome;
  if (out == TransitionOutcome::kOverloaded || out == TransitionOutcome::kShuttingDown) {
    shared_.breaker.record_failure();
  } else {
    shared_.breaker.record_success();
  }
  l.discover_outcome = transition_outcome_name(out);

  if (is_bucket_not_found(*reply)) {
    return mark_deleted(t);
  }
  if (out == TransitionOutcome::kNotFound) {
    // A tombstone whose counter total dropped (for example after a partial GC) goes straight to
    // collect() so its remaining counters and state can be reclaimed.
    return t.state.deleted && t.total < t.state.last_cnt ? collect(t, snap) : tombstone(t);
  }
  if (out != TransitionOutcome::kDiscovered) {
    return t.drop("discover_" + l.discover_outcome);
  }
  const auto& snapshot = reply->snapshot;
  if (!snapshot) {
    return t.drop("discover_no_snapshot");
  }
  if (t.state.pending) {
    return resume(t, *snapshot);
  }
  return score(t, *snapshot);
}

Worker::Evaluation Worker::score(Task& t, const ObjectSnapshot& object) {
  auto& l = t.log;
  const auto& st = t.state;
  const auto& policy = shared_.config.policy;
  l.revived = st.deleted;
  bool fresh = !st.generation || st.deleted;
  l.delta = std::max<std::int64_t>(0, t.total - st.last_cnt);
  l.k = fresh ? 1 : std::max<std::int64_t>(1, l.today - st.last_eval_day);
  auto value = ewma_update(fresh ? 0 : st.score, *l.delta, *l.k, policy.ewma_alpha);
  if (!value) {
    return t.drop("score_invalid");
  }
  // Without live state, decay from the schedule day rather than treating accesses as arriving
  // right before today.
  if (fresh && t.job().day >= 0 && t.job().day < l.today - 1) {
    *value *= go_pow(1 - policy.ewma_alpha, static_cast<double>(l.today - 1 - t.job().day));
  }
  l.score_after = *value;

  auto decision = decide(policy, *value, object, t.job().key, l.today);
  if (!decision) {
    return t.drop(decision.error().code == EDOM ? "score_invalid" : "overflow");
  }
  l.blocked_reason = decision->blocked_reason;
  if (decision->action == ActionType::kTransition) {
    l.path = "transition";
    l.target = decision->target;
    t.state = {st.generation, *value, l.today, -1, t.total, false, std::nullopt};
    return Claim{object.mtime_ns, decision->want_tier, false};
  }
  l.path = "recalc";
  l.next_eval_day = decision->next_eval_day.value_or(-1);
  return save(t,
              {st.generation + 1, *value, l.today, *l.next_eval_day, t.total, false, std::nullopt});
}

Worker::Cas Worker::cas(Task& t, const TieringState* desired) {
  const auto& key = t.job().key;
  std::optional<std::string> bytes;
  if (desired) {
    auto data = encode_tiering_state(*desired);
    if (!data) {
      t.drop("state_corrupt");
      return Cas::Dropped;
    }
    bytes.emplace(reinterpret_cast<const char*>(data->data()), data->size());
  }
  auto result = bytes ? stores_.state->compare_and_swap(t.oid, key, t.raw, *bytes)
                      : stores_.state->compare_and_delete(t.oid, key, t.raw);
  if (!result) {
    const auto& e = result.error();
    if (e.kind == ErrorKind::kConflict || e.kind == ErrorKind::kNotFound) {
      return Cas::Conflict;
    }
    if (e.kind != ErrorKind::kUnknownOutcome) {
      t.drop(reason("state_write", e));
      return Cas::Dropped;
    }

    // Readback classifies current bytes, not write history: a later writer may supersede a CAS that
    // actually applied. Missing state matches an empty expected value on initial insert.
    auto current = stores_.state->read(t.oid, key);
    if (!current) {
      t.drop(reason("cas_unknown", current.error()));
      return Cas::Dropped;
    }
    if (*current != bytes) {
      if (current->value_or("") != t.raw) {
        return Cas::Conflict;
      }
      t.drop("cas_unknown_not_applied");
      return Cas::Dropped;
    }
  }
  if (bytes) {
    t.raw = std::move(*bytes);
  }
  return Cas::Applied;
}

Worker::ResultCode Worker::save(Task& t, const TieringState& next, bool repair, bool hint) {
  auto result = cas(t, &next);
  if (result == Cas::Dropped) {
    return ResultCode::Dropped;
  }
  if (result == Cas::Conflict) {
    return repair ? conflict(t) : ResultCode::Conflict;
  }
  if (hooks_.after_commit) {
    hooks_.after_commit();
  }
  t.invalidate = true;
  t.log.gen_after = next.generation;
  t.log.next_eval_day = next.next_eval_day;
  return schedule(t, next.next_eval_day, hint);
}

Worker::ResultCode Worker::conflict(Task& t) {
  t.invalidate = true;
  // Re-reading the winner is best-effort to avoid stranding a schedule entry when the winner
  // already committed; if the read fails or the state is missing/corrupt, keep the old entry for
  // the next pass and still report conflict.
  auto raw = stores_.state->read(t.oid, t.job().key);
  if (raw) {
    const auto& bytes = *raw;
    if (!bytes) {
      return ResultCode::Conflict;
    }
    auto winner = decode(*bytes);
    const auto d = t.job().day;
    if (winner && d >= 0 && !winner->pending && (winner->deleted || winner->last_eval_day >= d)) {
      if (schedule(t, winner->next_eval_day) == ResultCode::Dropped) {
        return ResultCode::Dropped;
      }
    }
  }
  return ResultCode::Conflict;
}

bool Worker::insert(Task& t, std::int64_t next) {
  auto& j = t.job();
  auto result = stores_.schedule->insert(entry(j, next), {&j.key, 1});
  if (!result) {
    t.drop(reason("schedule_insert", result.error()));
  }
  return result.has_value();
}

Worker::ResultCode Worker::schedule(Task& t, std::int64_t next, bool hint) {
  // Keep a scheduled job's old entry for retry until required inserts succeed; a crash after
  // insert may leave both entries, and some jobs intentionally have no successor.
  if (next >= 0 && !insert(t, next)) {
    return ResultCode::Dropped;
  }
  if (hint) {
    if (!insert(t, t.log.today)) {
      return ResultCode::Dropped;
    }
    t.log.hint_moved = true;
  }
  remove_closed(t);
  return ResultCode::Committed;
}

void Worker::remove_closed(Task& t) {
  const auto& j = t.job();
  // Manual eval (day < 0) skips schedule cleanup; gc_wait() still inserts its GC day.
  if (j.day < 0) {
    return;
  }
  auto now =
      std::chrono::floor<std::chrono::seconds>(shared_.clock.now()).time_since_epoch().count();
  auto closed = closed_day(now, shared_.config.close_grace_ms, shared_.day_seconds);
  if (!closed) {
    if (shared_.diagnostic) {
      shared_.diagnostic({.level = "warn",
                          .component = "worker",
                          .op = "closed_day",
                          .error = closed.error().message});
    }
    return;
  }
  // Open days are still accepting writes; leave their entries for the scheduler once closed.
  if (j.day > *closed) {
    return;
  }
  auto oid = entry(j, j.day);
  auto result = stores_.schedule->remove_key(oid, j.key);
  if (result) {
    t.log.entry_deleted = true;
    return;
  }
  // Cleanup failure may be an unknown outcome; if the entry remains, retrying is harmless.
  t.delete_error = true;
  ++shared_.metrics.entry_delete_error;
  if (shared_.diagnostic) {
    shared_.diagnostic({.level = "warn",
                        .component = "worker",
                        .op = "delete_key",
                        .oid = oid,
                        .key_hex = t.log.key_hex,
                        .error = result.error().message});
  }
}
}  // namespace tiering::agent
