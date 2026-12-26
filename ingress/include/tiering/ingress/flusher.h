// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <cstdint>
#include <random>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include "tiering/clock.h"
#include "tiering/error.h"
#include "tiering/identity.h"
#include "tiering/ingress/config.h"
#include "tiering/ingress/control_cache.h"
#include "tiering/ingress/metrics.h"
#include "tiering/ingress/pipeline.h"
#include "tiering/ingress/retry.h"
#include "tiering/store.h"

namespace tiering::ingress {

// Per-worker BatchSink that resolves bucket control via a shared ControlCache, groups deltas by
// destination counter object, splits them into bounded chunks, and writes counters then schedule
// hints. Each Flusher owns no store handles and uses the caller-supplied thread-local stores.
class Flusher final : public BatchSink {
 public:
  Flusher(int worker_id, const Config& config, ControlStore& control_store,
          CounterStore& counter_store, ScheduleStore& schedule_store, ControlCache& control_cache,
          Metrics& metrics, Clock& clock, std::uint64_t rng_seed = 0);

  ~Flusher() override = default;
  Flusher(const Flusher&) = delete;
  Flusher& operator=(const Flusher&) = delete;
  Flusher(Flusher&&) = delete;
  Flusher& operator=(Flusher&&) = delete;

  Result<void> flush_batch(DeltaBatch& batch, std::stop_token stop) override;
  void release_prepared_chunks() override;

 private:
  struct CounterGroup {
    std::string counter_oid;
    BucketId bucket;
    std::uint64_t shard_version = 0;
    std::uint64_t shard_number = 0;
    std::vector<std::string> keys;
  };

  Result<Resolution> resolve_bucket(const BucketId& bucket, std::string_view bucket_name,
                                    const std::stop_token& stop);

  std::vector<std::vector<std::string>> split_into_chunks(
      const std::vector<std::string>& keys) const;

  const Config& config_;
  ControlStore& control_store_;
  CounterStore& counter_store_;
  ScheduleStore& schedule_store_;
  ControlCache& control_cache_;
  Metrics& metrics_;
  Clock& clock_;
  std::mt19937_64 prng_;
  RandomSource rng_;
  std::int64_t prepared_held_ = 0;
};

}  // namespace tiering::ingress
