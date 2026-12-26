// SPDX-License-Identifier: LGPL-2.1-or-later
#include "chunk_writer.h"

#include <chrono>
#include <cstdint>
#include <expected>
#include <limits>
#include <map>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tiering/clock.h"
#include "tiering/error.h"
#include "tiering/identity.h"
#include "tiering/ingress/config.h"
#include "tiering/ingress/metrics.h"
#include "tiering/ingress/pipeline.h"
#include "tiering/ingress/retry.h"
#include "tiering/rados_names.h"
#include "tiering/store.h"

namespace tiering::ingress {
namespace {

Error with_phase(const Error& err, std::string_view phase) {
  return Error{
      .kind = err.kind,
      .code = err.code,
      .message = err.message,
      .phase = std::string(phase),
  };
}

void erase_keys(DeltaBatch& batch, const BucketId& bucket, std::span<const std::string> keys) {
  for (const auto& key : keys) {
    batch.erase(ObjectId{.bucket = bucket, .storage_key = key});
  }
}

std::uint64_t sum_chunk_delta(const DeltaBatch& batch, const BucketId& bucket,
                              std::span<const std::string> keys) {
  std::uint64_t total = 0;
  for (const auto& key : keys) {
    const auto it = batch.find(ObjectId{.bucket = bucket, .storage_key = key});
    if (it != batch.end() && it->second.count > 0) {
      total = saturating_add(total, static_cast<std::uint64_t>(it->second.count));
    }
  }
  return total;
}

// A counter value equal to one we prepared can only come from an earlier write of this chunk,
// because ingress is the only writer that increments its counter object (GC only deletes).
bool has_ghost_commit(const std::map<std::string, std::int64_t>& last_prepared,
                      const std::map<std::string, std::string>& existing) {
  for (const auto& [key, prepared_value] : last_prepared) {
    const auto it = existing.find(key);
    if (it == existing.end()) {
      continue;
    }
    const auto parsed = parse_canonical_int64(it->second);
    if (parsed && *parsed == prepared_value) {
      return true;
    }
  }
  return false;
}

}  // namespace

ChunkWriter::ChunkWriter(const Config& config, CounterStore& counter_store,
                         ScheduleStore& schedule_store, Metrics& metrics, Clock& clock,
                         const RandomSource& rng, std::int64_t& prepared_held)
    : config_(config),
      counter_store_(counter_store),
      schedule_store_(schedule_store),
      metrics_(metrics),
      clock_(clock),
      rng_(rng),
      prepared_held_(prepared_held) {}

void ChunkWriter::release_one_prepared() noexcept {
  if (prepared_held_ > 0) {
    metrics_.add_gauge(Metric::kPendingPreparedChunks, -1);
    --prepared_held_;
  }
}

void ChunkWriter::commit_chunk(const BucketId& bucket, std::span<const std::string> valid_keys,
                               std::uint64_t committed_delta, DeltaBatch& batch) {
  metrics_.add(Metric::kCommittedCounterDelta, committed_delta);
  release_one_prepared();
  erase_keys(batch, bucket, valid_keys);
}

Result<void> ChunkWriter::write_chunk(std::string_view oid, const BucketId& bucket,
                                      std::uint64_t shard_version, std::uint64_t shard_number,
                                      std::span<const std::string> chunk_keys, DeltaBatch& batch,
                                      const std::stop_token& stop) {
  int conflicts = 0;
  std::map<std::string, std::int64_t> last_prepared;
  std::vector<std::string> last_valid_keys;
  std::uint64_t last_chunk_delta = 0;

  RetryBudget set_budget(clock_, config_.counter_set_max_attempts,
                         config_.counter_set_max_elapsed(), config_.retry_base(),
                         config_.retry_max());

  for (;;) {
    std::map<std::string, std::string> existing;
    Error err{};
    // Earlier rounds may have already accounted for overflowing keys.
    const auto chunk_delta = sum_chunk_delta(batch, bucket, chunk_keys);
    const ReadOutcome read_res = read_phase(oid, chunk_delta, chunk_keys, stop, existing, err);
    if (read_res == ReadOutcome::kDropped) {
      erase_keys(batch, bucket, chunk_keys);
      return {};
    }
    if (read_res == ReadOutcome::kCancelled || read_res == ReadOutcome::kError) {
      return std::unexpected(std::move(err));
    }

    // Ghost commit check: if a conflict follow-up read already shows a total we prepared, our
    // earlier write landed after all. Commit it without adding the delta a second time.
    if (!last_prepared.empty() && has_ghost_commit(last_prepared, existing)) {
      metrics_.inc(Metric::kGhostCommits);
      commit_chunk(bucket, last_valid_keys, last_chunk_delta, batch);
      return schedule_phase(bucket, shard_version, shard_number, last_valid_keys, stop);
    }

    PreparedChunk chunk = prepare_phase(bucket, chunk_keys, existing, batch);
    if (chunk.updates.empty()) {
      erase_keys(batch, bucket, chunk_keys);
      return {};
    }

    metrics_.add_gauge(Metric::kPendingPreparedChunks, 1);
    ++prepared_held_;

    // Track prepared values before calling compare_and_swap so a later conflict round can detect
    // a delayed write from this attempt.
    last_prepared = chunk.prepared;
    last_valid_keys = chunk.valid_keys;
    last_chunk_delta = chunk.committed_delta;

    const SetOutcome set_res = set_phase(oid, chunk, set_budget, stop, err);
    switch (set_res) {
      case SetOutcome::kCommitted:
        commit_chunk(bucket, chunk.valid_keys, chunk.committed_delta, batch);
        return schedule_phase(bucket, shard_version, shard_number, chunk.valid_keys, stop);

      case SetOutcome::kDropped:
        release_one_prepared();
        erase_keys(batch, bucket, chunk.valid_keys);
        return {};

      case SetOutcome::kCancelled:
        release_one_prepared();
        return std::unexpected(std::move(err));

      case SetOutcome::kError:
        // Worker parks; keep prepared_held_ until release_prepared_chunks() runs.
        return std::unexpected(std::move(err));

      case SetOutcome::kUnresolved:
        // Worker parks; keep prepared_held_ until release_prepared_chunks() runs.
        metrics_.add(Metric::kUnresolvedDelta, chunk.committed_delta);
        metrics_.set_gauge(Metric::kReadyState, 0);
        erase_keys(batch, bucket, chunk.valid_keys);
        return std::unexpected(std::move(err));

      case SetOutcome::kConflict:
        metrics_.inc(Metric::kSetConflicts);
        ++conflicts;
        release_one_prepared();
        if (conflicts >= config_.counter_cas_conflict_max_attempts) {
          metrics_.inc(Metric::kSetConflictRetryExhausted);
          metrics_.add(Metric::kDroppedDeltaConflict, chunk.committed_delta);
          erase_keys(batch, bucket, chunk.valid_keys);
          return {};
        }
        break;
    }
  }
}

ChunkWriter::ReadOutcome ChunkWriter::read_phase(std::string_view oid, std::uint64_t chunk_delta,
                                                 std::span<const std::string> chunk_keys,
                                                 const std::stop_token& stop,
                                                 std::map<std::string, std::string>& out_existing,
                                                 Error& out_error) {
  RetryBudget read_budget(clock_, config_.counter_read_max_attempts,
                          config_.counter_read_max_elapsed(), config_.retry_base(),
                          config_.retry_max());

  for (;;) {
    if (stop.stop_requested()) {
      out_error = Error{.kind = ErrorKind::kCancelled, .message = "context canceled"};
      return ReadOutcome::kCancelled;
    }
    if (!read_budget.can_attempt()) {
      metrics_.inc(Metric::kReadRetryExhausted);
      metrics_.add(Metric::kDroppedDeltaRead, chunk_delta);
      return ReadOutcome::kDropped;
    }

    read_budget.record_attempt();
    metrics_.inc(Metric::kReadAttempts);

    auto read_res = counter_store_.read(oid, chunk_keys);
    if (read_res) {
      out_existing = std::move(*read_res);
      return ReadOutcome::kOk;
    }

    metrics_.inc(Metric::kReadErrors);
    const Error& err = read_res.error();
    if (err.kind == ErrorKind::kPermanent) {
      metrics_.inc(Metric::kPermanentErrors);
      metrics_.set_gauge(Metric::kReadyState, 0);
      out_error = with_phase(err, "counter_read");
      return ReadOutcome::kError;
    }
    if (err.kind != ErrorKind::kTransient) {
      metrics_.set_gauge(Metric::kReadyState, 0);
      out_error = with_phase(err, "counter_read");
      return ReadOutcome::kError;
    }

    if (!read_budget.sleep(stop, rng_)) {
      if (stop.stop_requested()) {
        out_error = Error{.kind = ErrorKind::kCancelled, .message = "context canceled"};
        return ReadOutcome::kCancelled;
      }
      metrics_.inc(Metric::kReadRetryExhausted);
      metrics_.add(Metric::kDroppedDeltaRead, chunk_delta);
      return ReadOutcome::kDropped;
    }
  }
}

ChunkWriter::PreparedChunk ChunkWriter::prepare_phase(
    const BucketId& bucket, std::span<const std::string> chunk_keys,
    const std::map<std::string, std::string>& existing, DeltaBatch& batch) {
  PreparedChunk chunk;
  chunk.updates.reserve(chunk_keys.size());
  chunk.valid_keys.reserve(chunk_keys.size());

  for (const auto& key : chunk_keys) {
    const ObjectId obj_id{.bucket = bucket, .storage_key = key};
    const auto batch_it = batch.find(obj_id);
    if (batch_it == batch.end() || batch_it->second.count <= 0) {
      continue;
    }

    const std::int64_t delta = batch_it->second.count;
    std::int64_t old_total = 0;
    std::string expected;

    const auto existing_it = existing.find(key);
    if (existing_it != existing.end()) {
      // An existing empty value fails canonical parsing and is treated as an invalid counter;
      // the empty expected string matches absent or empty in RADOS and resets it cleanly.
      const auto parsed = parse_canonical_int64(existing_it->second);
      if (parsed) {
        old_total = *parsed;
        expected = existing_it->second;
      } else {
        metrics_.inc(Metric::kInvalidCounterResets);
        old_total = 0;
        expected = existing_it->second;
      }
    }

    if (delta > std::numeric_limits<std::int64_t>::max() - old_total) {
      metrics_.add(Metric::kInvalidCounterDeltaDropped, static_cast<std::uint64_t>(delta));
      batch.erase(batch_it);
      continue;
    }

    // Every counter write compares against the exact raw bytes just read (or empty when absent or
    // resetting an empty value).
    const std::int64_t new_total = old_total + delta;
    chunk.updates.push_back(
        CounterStore::Update{.key = key, .expected = expected, .total = new_total});
    chunk.expect.emplace(key, std::move(expected));
    chunk.prepared.emplace(key, new_total);
    chunk.valid_keys.push_back(key);
    chunk.committed_delta =
        saturating_add(chunk.committed_delta, static_cast<std::uint64_t>(delta));
  }

  return chunk;
}

ChunkWriter::SetOutcome ChunkWriter::set_phase(std::string_view oid, const PreparedChunk& chunk,
                                               RetryBudget& set_budget, const std::stop_token& stop,
                                               Error& out_error) {
  for (;;) {
    if (stop.stop_requested()) {
      out_error = Error{.kind = ErrorKind::kCancelled, .message = "context canceled"};
      return SetOutcome::kCancelled;
    }
    if (!set_budget.can_attempt()) {
      metrics_.inc(Metric::kSetRetryExhausted);
      metrics_.add(Metric::kDroppedDeltaSet, chunk.committed_delta);
      return SetOutcome::kDropped;
    }

    set_budget.record_attempt();
    metrics_.inc(Metric::kSetAttempts);

    const Result<void> cas_res = counter_store_.compare_and_swap(oid, chunk.updates);
    if (cas_res) {
      return SetOutcome::kCommitted;
    }

    const Error& err = cas_res.error();
    if (err.kind == ErrorKind::kConflict) {
      return SetOutcome::kConflict;
    }
    if (err.kind == ErrorKind::kPermanent) {
      metrics_.inc(Metric::kPermanentErrors);
      metrics_.set_gauge(Metric::kReadyState, 0);
      out_error = with_phase(err, "counter_set");
      return SetOutcome::kError;
    }
    if (err.kind == ErrorKind::kTransient) {
      metrics_.inc(Metric::kSetErrors);
      if (!set_budget.sleep(stop, rng_)) {
        if (stop.stop_requested()) {
          out_error = Error{.kind = ErrorKind::kCancelled, .message = "context canceled"};
          return SetOutcome::kCancelled;
        }
        metrics_.inc(Metric::kSetRetryExhausted);
        metrics_.add(Metric::kDroppedDeltaSet, chunk.committed_delta);
        return SetOutcome::kDropped;
      }
      continue;
    }

    // Unknown outcome or unclassified failure: read back to determine whether the write landed.
    metrics_.inc(Metric::kSetUnknown);
    const UnknownResolution resolution = resolve_unknown(oid, chunk, stop);
    switch (resolution) {
      case UnknownResolution::kApplied:
        metrics_.inc(Metric::kSetUnknownApplied);
        return SetOutcome::kCommitted;

      case UnknownResolution::kNotApplied:
        metrics_.inc(Metric::kSetUnknownNotApplied);
        if (!set_budget.sleep(stop, rng_)) {
          if (stop.stop_requested()) {
            out_error = Error{.kind = ErrorKind::kCancelled, .message = "context canceled"};
            return SetOutcome::kCancelled;
          }
          metrics_.inc(Metric::kSetRetryExhausted);
          metrics_.add(Metric::kDroppedDeltaSet, chunk.committed_delta);
          return SetOutcome::kDropped;
        }
        continue;

      case UnknownResolution::kConflict:
        metrics_.inc(Metric::kSetUnknownConflict);
        return SetOutcome::kConflict;

      case UnknownResolution::kUnresolved:
        out_error = with_phase(err, "counter_set");
        return SetOutcome::kUnresolved;
    }
  }
}

// Reads back counters after an unknown write outcome. Because ingress is the only incrementing
// writer of its counter object, any key matching its prepared value proves our write landed. If a
// write landed and GC subsequently removed every key in the chunk, that is indistinguishable from
// "not applied and GC removed"; we classify it as a conflict so the delta applies to a new
// lifecycle.
ChunkWriter::UnknownResolution ChunkWriter::resolve_unknown(std::string_view oid,
                                                            const PreparedChunk& chunk,
                                                            const std::stop_token& stop) {
  RetryBudget read_budget(clock_, config_.counter_read_max_attempts,
                          config_.counter_read_max_elapsed(), config_.retry_base(),
                          config_.retry_max());
  std::map<std::string, std::string> current;

  for (;;) {
    if (stop.stop_requested() || !read_budget.can_attempt()) {
      return UnknownResolution::kUnresolved;
    }

    read_budget.record_attempt();
    metrics_.inc(Metric::kReadAttempts);

    auto read_res = counter_store_.read(oid, chunk.valid_keys);
    if (read_res) {
      current = std::move(*read_res);
      break;
    }

    metrics_.inc(Metric::kReadErrors);
    if (read_res.error().kind != ErrorKind::kTransient) {
      return UnknownResolution::kUnresolved;
    }
    if (!read_budget.sleep(stop, rng_)) {
      return UnknownResolution::kUnresolved;
    }
  }

  for (const auto& key : chunk.valid_keys) {
    const auto it = current.find(key);
    if (it == current.end()) {
      continue;
    }
    const auto parsed = parse_canonical_int64(it->second);
    if (parsed && *parsed == chunk.prepared.at(key)) {
      return UnknownResolution::kApplied;
    }
  }

  bool all_not_applied = true;
  for (const auto& key : chunk.valid_keys) {
    const std::string& expected = chunk.expect.at(key);
    const auto it = current.find(key);
    const bool matches = (it == current.end()) ? expected.empty() : (it->second == expected);
    if (!matches) {
      all_not_applied = false;
      break;
    }
  }
  return all_not_applied ? UnknownResolution::kNotApplied : UnknownResolution::kConflict;
}

Result<void> ChunkWriter::schedule_phase(const BucketId& bucket, std::uint64_t shard_version,
                                         std::uint64_t shard_number,
                                         std::span<const std::string> valid_keys,
                                         const std::stop_token& stop) {
  if (stop.stop_requested()) {
    metrics_.inc(Metric::kScheduleMissing);
    return fail(ErrorKind::kCancelled, "context canceled", 0, "schedule");
  }

  const std::int64_t unix_seconds =
      std::chrono::duration_cast<std::chrono::seconds>(clock_.now().time_since_epoch()).count();
  const Result<std::int64_t> day = day_index(unix_seconds, config_.day_seconds);
  if (!day) {
    metrics_.inc(Metric::kScheduleErrors);
    metrics_.inc(Metric::kScheduleMissing);
    return {};
  }

  const Result<std::string> sched_oid =
      schedule_oid(*day, bucket.tenant, bucket.instance, shard_version, shard_number);
  if (!sched_oid) {
    metrics_.inc(Metric::kScheduleErrors);
    metrics_.inc(Metric::kScheduleMissing);
    return {};
  }

  RetryBudget sched_budget(clock_, config_.schedule_max_attempts, config_.schedule_max_elapsed(),
                           config_.retry_base(), config_.retry_max());
  for (;;) {
    if (stop.stop_requested()) {
      metrics_.inc(Metric::kScheduleMissing);
      return fail(ErrorKind::kCancelled, "context canceled", 0, "schedule");
    }
    if (!sched_budget.can_attempt()) {
      metrics_.inc(Metric::kScheduleMissing);
      metrics_.inc(Metric::kScheduleRetryExhausted);
      return {};
    }

    sched_budget.record_attempt();
    metrics_.inc(Metric::kScheduleAttempts);

    const Result<void> insert_res = schedule_store_.insert(*sched_oid, valid_keys);
    if (insert_res) {
      return {};
    }

    metrics_.inc(Metric::kScheduleErrors);
    if (insert_res.error().kind == ErrorKind::kPermanent) {
      metrics_.inc(Metric::kScheduleMissing);
      metrics_.inc(Metric::kPermanentErrors);
      metrics_.set_gauge(Metric::kReadyState, 0);
      return {};
    }

    if (stop.stop_requested()) {
      metrics_.inc(Metric::kScheduleMissing);
      return fail(ErrorKind::kCancelled, "context canceled", 0, "schedule");
    }
    if (!sched_budget.sleep(stop, rng_)) {
      metrics_.inc(Metric::kScheduleMissing);
      metrics_.inc(Metric::kScheduleRetryExhausted);
      return {};
    }
  }
}

}  // namespace tiering::ingress
