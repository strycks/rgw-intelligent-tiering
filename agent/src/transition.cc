// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/transition.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <stop_token>

#include "tiering/agent/dispatch.h"
#include "tiering/agent/job.h"
#include "tiering/agent/worker.h"
#include "tiering/error.h"
#include "tiering/policy.h"
#include "tiering/tiering_state.h"
#include "tiering/transition_protocol.h"

namespace tiering::agent {
using Outcome = TransitionOutcome;

Worker::Evaluation Worker::resume(Task& t, const ObjectSnapshot& object) {
  const auto& policy = shared_.config.policy;
  int want = tier_of(policy, t.log.target);
  bool hint = t.total > t.state.last_cnt;
  if (want < 0) {
    return commit(t, Outcome::kInvalidRequest, want, hint);
  }
  if (want == tier_of(policy, object.storage_class)) {
    return commit(t, Outcome::kAlreadyInTarget, want, hint);
  }
  return Claim{object.mtime_ns, want, hint};
}

Worker::ResultCode Worker::execute(Task& t, const Claim& claim, const std::stop_token& stop) {
  if (stop.stop_requested()) {
    return t.drop("transition_lane_canceled");
  }
  auto now = shared_.clock.now();
  if (day(now) != t.log.today) {
    return t.drop("transition_day_changed");
  }
  if (shared_.breaker.is_open()) {
    ++shared_.metrics.breaker_rejected;
    return t.drop("transition_breaker_open");
  }

  // Stamp the lease right before CAS1 so time spent waiting in the lane does not shorten it.
  auto& st = t.state;
  ++st.generation;
  st.pending = PendingTransition{millis(now) + static_cast<std::uint64_t>(shared_.config.lease_ms),
                                 t.log.target, new_job_id(stores_.random)};
  auto result = cas(t, &st);
  if (result == Cas::Conflict) {
    return conflict(t);
  }
  if (result == Cas::Dropped) {
    return ResultCode::Dropped;
  }

  if (hooks_.after_claim) {
    hooks_.after_claim();
  }
  return commit(t, retry(t, claim.mtime, stop), claim.want, claim.hint);
}

Outcome Worker::retry(const Task& t, std::uint64_t mtime, const std::stop_token& stop) {
  const auto& cfg = shared_.config;
  const auto& p = t.state.pending;
  if (!p) {
    return Outcome::kUnknown;
  }
  TransitionRequest req{p->job_id, {t.job().bucket, t.job().key}, t.bucket_name, p->target, mtime};
  Backoff backoff{cfg.retry_base(), cfg.retry_max(),
                  [this] { return static_cast<double>(stores_.random() >> 11) * 0x1p-53; }};
  int attempts = 0;
  Outcome out = Outcome::kUnknown;
  while (!stop.stop_requested()) {
    auto reply = shared_.client.transition(req, cfg.transition_rpc_timeout(), stop);
    // Only kCancelled skips breaker and outcome metrics; after sending bytes, the client maps stop
    // to kUnknownOutcome, which counts below.
    if (!reply && reply.error().kind == ErrorKind::kCancelled) {
      return Outcome::kUnknown;
    }

    bool accepted = reply && accepts(req, *reply);
    out = accepted ? reply->outcome : Outcome::kUnknown;
    bool overloaded = out == Outcome::kOverloaded || out == Outcome::kShuttingDown;
    if (!accepted || overloaded) {
      shared_.breaker.record_failure();
    } else {
      shared_.breaker.record_success();
    }
    shared_.metrics.inc_outcome(transition_outcome_name(out));

    if (!(overloaded || out == Outcome::kBusy || out == Outcome::kRetryable) ||
        attempts + 1 >= cfg.transition_max_attempts) {
      break;
    }

    // Backoff::delay_ms increments `attempts`. Budget sleep and one RPC timeout before sleeping;
    // a late wake is not re-checked before the next RPC.
    const auto now = millis(shared_.clock.now());
    const auto delay =
        std::max<std::int64_t>(1, static_cast<std::int64_t>(backoff.delay_ms(attempts)));
    if (now >= p->lease_until_unix_ms ||
        static_cast<std::uint64_t>(delay + cfg.transition_rpc_timeout_ms) >=
            p->lease_until_unix_ms - now) {
      break;
    }
    if (!shared_.clock.sleep_for(std::chrono::milliseconds(delay), stop)) {
      break;
    }
  }
  return out;
}

Worker::ResultCode Worker::commit(Task& t, Outcome out, int want, bool hint) {
  auto& l = t.log;
  l.transition_outcome = transition_outcome_name(out);
  const auto& policy = shared_.config.policy;
  auto next = t.state;
  ++next.generation;
  switch (out) {
    case Outcome::kCompleted:
    case Outcome::kAlreadyInTarget: {
      auto day = next_eval_day(policy, next.score, want, l.today);
      if (!day) {
        return t.drop("overflow");
      }
      next.next_eval_day = day->value_or(-1);
      break;
    }
    case Outcome::kStale:
    case Outcome::kUnsupported:
    case Outcome::kInvalidRequest:
    case Outcome::kInternalError: {
      auto day = add_days(l.today, policy.defer_days);
      if (!day) {
        return t.drop("overflow");
      }
      next.next_eval_day = *day;
      break;
    }
    case Outcome::kNotFound:
      return tombstone(t);
    case Outcome::kOverloaded:
    case Outcome::kShuttingDown:
    case Outcome::kRetryable:
    case Outcome::kUnknown:
    case Outcome::kBusy:
    case Outcome::kDiscovered:
      return defer(t, out);
  }
  next.pending.reset();
  return save(t, next, false, hint);
}

Worker::ResultCode Worker::defer(Task& t, Outcome out) {
  auto& st = t.state;
  if (!st.pending) {
    return t.drop("state_corrupt");
  }
  const auto lease = st.pending->lease_until_unix_ms;
  auto shorter = millis(shared_.clock.now()) +
                 static_cast<std::uint64_t>(shared_.config.transition_requeue_delay_ms);
  // Only shorten leases on definite refusals proving no attempt for this claim is still running.
  // Never extend a lease. Leave unknown and busy leases unchanged.
  if (shorter >= lease || (out != Outcome::kOverloaded && out != Outcome::kShuttingDown &&
                           out != Outcome::kRetryable)) {
    t.lease = lease;
    return ResultCode::Deferred;
  }

  ++st.generation;
  st.pending->lease_until_unix_ms = shorter;
  auto result = cas(t, &st);
  if (result == Cas::Dropped) {
    return ResultCode::Dropped;
  }
  if (result == Cas::Conflict) {
    return ResultCode::Conflict;
  }

  t.log.lease_requeued = true;
  t.log.gen_after = st.generation;
  ++shared_.metrics.transition_requeued;
  t.lease = shorter;
  return ResultCode::Deferred;
}
}  // namespace tiering::agent
