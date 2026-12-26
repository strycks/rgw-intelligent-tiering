// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/ingress/flusher.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <map>
#include <random>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "chunk_writer.h"
#include "tiering/clock.h"
#include "tiering/error.h"
#include "tiering/identity.h"
#include "tiering/ingress/config.h"
#include "tiering/ingress/control_cache.h"
#include "tiering/ingress/metrics.h"
#include "tiering/ingress/pipeline.h"
#include "tiering/ingress/retry.h"
#include "tiering/rados_names.h"
#include "tiering/store.h"

namespace tiering::ingress {

Flusher::Flusher(int worker_id, const Config& config, ControlStore& control_store,
                 CounterStore& counter_store, ScheduleStore& schedule_store,
                 ControlCache& control_cache, Metrics& metrics, Clock& clock,
                 std::uint64_t rng_seed)
    : config_(config),
      control_store_(control_store),
      counter_store_(counter_store),
      schedule_store_(schedule_store),
      control_cache_(control_cache),
      metrics_(metrics),
      clock_(clock),
      prng_(rng_seed != 0 ? rng_seed
                          : (static_cast<std::uint64_t>(clock.now().time_since_epoch().count()) +
                             static_cast<std::uint64_t>(worker_id) * 10007ULL)),
      rng_([this](std::int64_t inclusive_max) {
        std::uniform_int_distribution<std::int64_t> dist(0, inclusive_max);
        return dist(prng_);
      }) {}

void Flusher::release_prepared_chunks() {
  if (prepared_held_ > 0) {
    metrics_.add_gauge(Metric::kPendingPreparedChunks, -prepared_held_);
    prepared_held_ = 0;
  }
}

Result<Resolution> Flusher::resolve_bucket(const BucketId& bucket, std::string_view bucket_name,
                                           const std::stop_token& stop) {
  RetryBudget budget(clock_, config_.control_max_attempts, config_.control_max_elapsed(),
                     config_.retry_base(), config_.retry_max());
  Result<Resolution> res =
      control_cache_.resolve(control_store_, bucket, bucket_name, budget, rng_, stop);
  if (!res) {
    if (res.error().kind == ErrorKind::kPermanent) {
      metrics_.inc(Metric::kPermanentErrors);
      metrics_.set_gauge(Metric::kReadyState, 0);
    }
    return res;
  }
  if (res->status == ResolutionStatus::kBudgetExhausted) {
    metrics_.inc(Metric::kControlRetryExhausted);
  }
  return res;
}

std::vector<std::vector<std::string>> Flusher::split_into_chunks(
    const std::vector<std::string>& keys) const {
  std::vector<std::vector<std::string>> chunks;
  std::vector<std::string> current;
  std::size_t current_bytes = 0;

  const auto max_keys = static_cast<std::size_t>(std::max<std::int64_t>(1, config_.batch_max_keys));
  const auto max_bytes =
      static_cast<std::size_t>(std::max<std::int64_t>(1, config_.batch_max_bytes));

  for (const auto& key : keys) {
    // Approximate entry size: key bytes + decimal counter (~20 bytes) + OMAP overhead (~32 bytes).
    const std::size_t entry_bytes = key.size() + 20 + 32;
    if (current.size() >= max_keys ||
        (!current.empty() &&
         (entry_bytes > max_bytes || current_bytes > max_bytes - entry_bytes))) {
      chunks.push_back(std::move(current));
      current.clear();
      current_bytes = 0;
    }
    current.push_back(key);
    current_bytes += entry_bytes;
  }

  if (!current.empty()) {
    chunks.push_back(std::move(current));
  }
  return chunks;
}

Result<void> Flusher::flush_batch(DeltaBatch& batch, std::stop_token stop) {
  if (batch.empty()) {
    return {};
  }
  if (stop.stop_requested()) {
    return fail(ErrorKind::kCancelled, "context canceled");
  }

  const SteadyTime start = clock_.steady_now();
  metrics_.set_gauge(Metric::kLastBatchSize, static_cast<std::int64_t>(batch.size()));

  // 1. Resolve bucket control for every unique bucket in the batch.
  std::map<BucketId, Resolution> resolved;
  for (const auto& [obj_id, entry] : batch) {
    if (stop.stop_requested()) {
      return fail(ErrorKind::kCancelled, "context canceled");
    }
    if (resolved.contains(obj_id.bucket)) {
      continue;
    }

    Result<Resolution> res = resolve_bucket(obj_id.bucket, entry.bucket_name, stop);
    if (!res) {
      if (res.error().kind != ErrorKind::kCancelled || !stop.stop_requested()) {
        metrics_.set_gauge(Metric::kReadyState, 0);
      }
      return std::unexpected(std::move(res.error()));
    }
    resolved.emplace(obj_id.bucket, std::move(*res));
  }

  // 2. Drop blocked, deleted, or exhausted buckets and group active entries by counter object.
  std::map<std::string, CounterGroup> groups;
  for (auto it = batch.begin(); it != batch.end();) {
    const ObjectId& obj_id = it->first;
    const DeltaEntry& entry = it->second;
    const Resolution& res = resolved.at(obj_id.bucket);

    if (res.status != ResolutionStatus::kReady) {
      const auto delta = entry.count > 0 ? static_cast<std::uint64_t>(entry.count) : 0U;
      if (res.status == ResolutionStatus::kBudgetExhausted) {
        metrics_.add(Metric::kDroppedDeltaControl, delta);
      } else if (res.status == ResolutionStatus::kResharding) {
        metrics_.add(Metric::kDroppedDeltasBlockedBucket, delta);
      } else {
        metrics_.add(Metric::kDroppedDeltasDeletedBucket, delta);
      }
      it = batch.erase(it);
      continue;
    }

    const std::uint64_t shard = object_shard_id(djb32(obj_id.storage_key), res.control.num_shards);
    const std::string cnt_oid = counter_oid(obj_id.bucket.tenant, obj_id.bucket.instance,
                                            res.control.shard_version, config_.ingress_id, shard);

    auto [group_it, inserted] = groups.try_emplace(cnt_oid);
    if (inserted) {
      group_it->second = CounterGroup{
          .counter_oid = cnt_oid,
          .bucket = obj_id.bucket,
          .shard_version = res.control.shard_version,
          .shard_number = shard,
          .keys = {},
      };
    }
    group_it->second.keys.push_back(obj_id.storage_key);
    ++it;
  }

  // 3. Flush each counter-object group chunk by chunk.
  ChunkWriter writer(config_, counter_store_, schedule_store_, metrics_, clock_, rng_,
                     prepared_held_);
  for (const auto& [cnt_oid, group] : groups) {
    if (stop.stop_requested()) {
      return fail(ErrorKind::kCancelled, "context canceled");
    }
    const auto chunks = split_into_chunks(group.keys);
    for (const auto& chunk_keys : chunks) {
      if (stop.stop_requested()) {
        return fail(ErrorKind::kCancelled, "context canceled");
      }
      Result<void> write_res = writer.write_chunk(cnt_oid, group.bucket, group.shard_version,
                                                  group.shard_number, chunk_keys, batch, stop);
      if (!write_res) {
        return write_res;
      }
    }
  }

  const auto dur_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(clock_.steady_now() - start).count();
  metrics_.set_gauge(Metric::kLastFlushDurationMs, dur_ms);
  metrics_.inc(Metric::kCompletedBatches);
  return {};
}

}  // namespace tiering::ingress
