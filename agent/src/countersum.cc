// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/agent/countersum.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "tiering/agent/job.h"
#include "tiering/rados_names.h"
#include "tiering/store.h"

namespace tiering::agent {
std::expected<Snapshot, SnapshotError> take_snapshot(CounterStore& store,
                                                     std::span<const std::uint32_t> ids,
                                                     const Job& job) {
  std::vector<std::string> oids;
  oids.reserve(ids.size());
  for (auto id : ids) {
    oids.push_back(
        counter_oid(job.bucket.tenant, job.bucket.instance, job.shard_version, id, job.shard));
  }
  auto results = store.read_each(oids, job.key);

  Snapshot snapshot;
  snapshot.items.reserve(ids.size());
  // Inspect each read and its bytes together so a later I/O error cannot mask bad data.
  for (std::size_t i = 0; i < ids.size(); ++i) {
    auto& result = results[i];
    if (!result) {
      return std::unexpected(SnapshotError{SnapshotProblem::Store, oids[i], result.error()});
    }
    std::int64_t value = 0;
    auto& raw = *result;
    if (raw) {
      auto parsed = parse_canonical_int64(*raw);
      if (!parsed) {
        return std::unexpected(SnapshotError{SnapshotProblem::Invalid, oids[i], std::nullopt});
      }
      value = *parsed;
      if (snapshot.total > std::numeric_limits<std::int64_t>::max() - value) {
        return std::unexpected(SnapshotError{SnapshotProblem::Overflow, oids[i], std::nullopt});
      }
      snapshot.total += value;
    }
    snapshot.items.push_back({ids[i], std::move(oids[i]), std::move(raw), value});
  }
  return snapshot;
}
}  // namespace tiering::agent
