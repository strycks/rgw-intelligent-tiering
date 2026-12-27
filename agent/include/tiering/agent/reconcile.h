// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once
#include <cstddef>
#include <cstdint>
#include <expected>
#include <ostream>
#include <stop_token>
#include <string>
#include <vector>

#include "tiering/agent/config.h"
#include "tiering/clock.h"
#include "tiering/error.h"
#include "tiering/store.h"

namespace tiering::agent {
// Aggregate counters emitted as the final `reconcile_summary` JSON line.
struct ReconcileSummary {
  std::size_t controls = 0;
  std::size_t counter_oids = 0;
  std::size_t keys = 0;
  std::size_t hints = 0;
  std::size_t errors = 0;
  std::size_t deleted_buckets = 0;
  std::size_t purge_due_buckets = 0;
  std::size_t purged_buckets = 0;
  std::size_t removed_oids = 0;
  std::size_t counter_pages = 0;
  std::size_t state_pages = 0;

  Result<std::string> line() const;
};

// Error returned by Reconciler::run() paired with the partial counters collected before failure.
struct ReconcileFailure {
  Error error;
  ReconcileSummary summary;
};

// Scans control, counter, state, and schedule pools to restore missing schedule hints and purge
// expired deleted buckets under a rate limit. Safe to call once per run; callers own all stores.
struct Reconciler {
  const Config& config;
  std::int64_t day_seconds;
  std::vector<std::uint32_t> ingress_ids;
  Clock& clock;
  StateStore& state;
  CounterStore& counters;
  ScheduleStore& schedule;
  ControlStore& control;

  // Runs a full reconcile pass and writes JSON log lines to `output`. When `dry_run` is true,
  // emits intended hints and purges without mutating stores. Non-cancellation errors in individual
  // groups or removals are counted in summary.errors so the rest of the pass continues.
  std::expected<ReconcileSummary, ReconcileFailure> run(bool dry_run, std::ostream& output,
                                                        std::stop_token stop = {}) const;
};
}  // namespace tiering::agent
