// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <cstdint>
#include <map>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include "tiering/clock.h"
#include "tiering/error.h"
#include "tiering/identity.h"
#include "tiering/ingress/config.h"
#include "tiering/ingress/metrics.h"
#include "tiering/ingress/pipeline.h"
#include "tiering/ingress/retry.h"
#include "tiering/store.h"

namespace tiering::ingress {

// Executes the read -> ghost check -> prepare -> compare-and-swap -> schedule state machine for
// a single counter-object chunk.
class ChunkWriter {
 public:
  ChunkWriter(const Config& config, CounterStore& counter_store, ScheduleStore& schedule_store,
              Metrics& metrics, Clock& clock, const RandomSource& rng, std::int64_t& prepared_held);

  Result<void> write_chunk(std::string_view oid, const BucketId& bucket,
                           std::uint64_t shard_version, std::uint64_t shard_number,
                           std::span<const std::string> chunk_keys, DeltaBatch& batch,
                           const std::stop_token& stop);

 private:
  struct PreparedChunk {
    std::vector<CounterStore::Update> updates;
    std::map<std::string, std::int64_t> prepared;
    std::map<std::string, std::string> expect;
    std::vector<std::string> valid_keys;
    std::uint64_t committed_delta = 0;
  };

  enum class ReadOutcome {
    kOk,
    kDropped,
    kCancelled,
    kError,
  };

  enum class SetOutcome {
    kCommitted,
    kConflict,
    kDropped,
    kCancelled,
    kUnresolved,
    kError,
  };

  enum class UnknownResolution {
    kApplied,
    kNotApplied,
    kConflict,
    kUnresolved,
  };

  ReadOutcome read_phase(std::string_view oid, std::uint64_t chunk_delta,
                         std::span<const std::string> chunk_keys, const std::stop_token& stop,
                         std::map<std::string, std::string>& out_existing, Error& out_error);

  PreparedChunk prepare_phase(const BucketId& bucket, std::span<const std::string> chunk_keys,
                              const std::map<std::string, std::string>& existing,
                              DeltaBatch& batch);

  SetOutcome set_phase(std::string_view oid, const PreparedChunk& chunk, RetryBudget& set_budget,
                       const std::stop_token& stop, Error& out_error);

  UnknownResolution resolve_unknown(std::string_view oid, const PreparedChunk& chunk,
                                    const std::stop_token& stop);

  void commit_chunk(const BucketId& bucket, std::span<const std::string> valid_keys,
                    std::uint64_t committed_delta, DeltaBatch& batch);

  Result<void> schedule_phase(const BucketId& bucket, std::uint64_t shard_version,
                              std::uint64_t shard_number, std::span<const std::string> valid_keys,
                              const std::stop_token& stop);

  void release_one_prepared() noexcept;

  const Config& config_;
  CounterStore& counter_store_;
  ScheduleStore& schedule_store_;
  Metrics& metrics_;
  Clock& clock_;
  const RandomSource& rng_;
  std::int64_t& prepared_held_;
};

}  // namespace tiering::ingress
