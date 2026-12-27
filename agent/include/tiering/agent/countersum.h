// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "tiering/agent/job.h"
#include "tiering/error.h"
#include "tiering/store.h"

namespace tiering::agent {
// Raw value and parsed count for one ingress shard. `raw` is empty when the key or object is
// absent so GC only compare-deletes counters that existed in the snapshot.
struct CounterItem {
  std::uint32_t ingress_id;
  std::string oid;
  std::optional<std::string> raw;
  std::int64_t value;
};

// Counter values observed across all configured ingress IDs and their overflow-checked sum.
struct Snapshot {
  std::vector<CounterItem> items;
  std::int64_t total = 0;
};
enum class SnapshotProblem { Store, Invalid, Overflow };

struct SnapshotError {
  SnapshotProblem problem;
  std::string oid;
  std::optional<Error> cause;
};

// Reads one key from every configured ingress counter object in `ids` using store.read_each() and
// returns their raw bytes and sum. Fails on the first store, parse, or overflow error in `ids`
// order.
std::expected<Snapshot, SnapshotError> take_snapshot(CounterStore& store,
                                                     std::span<const std::uint32_t> ids,
                                                     const Job& job);
}  // namespace tiering::agent
