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
struct CounterItem {
  std::uint32_t ingress_id;
  std::string oid;
  std::optional<std::string> raw;
  std::int64_t value;
};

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

std::expected<Snapshot, SnapshotError> take_snapshot(CounterStore& store,
                                                     std::span<const std::uint32_t> ids,
                                                     const Job& job);
}  // namespace tiering::agent
