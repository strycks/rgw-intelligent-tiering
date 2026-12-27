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

struct ReconcileFailure {
  Error error;
  ReconcileSummary summary;
};

struct Reconciler {
  const Config& config;
  std::int64_t day_seconds;
  std::vector<std::uint32_t> ingress_ids;
  Clock& clock;
  StateStore& state;
  CounterStore& counters;
  ScheduleStore& schedule;
  ControlStore& control;

  std::expected<ReconcileSummary, ReconcileFailure> run(bool dry_run, std::ostream& output,
                                                        std::stop_token stop = {}) const;
};
}  // namespace tiering::agent
