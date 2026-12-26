// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once
#include <cstdint>
#include <expected>
#include <span>
#include <string>

#include "tiering/clock.h"
#include "tiering/identity.h"
#include "tiering/store.h"

namespace tiering::agent {
struct InspectError {
  std::string step;
  std::string message;
};

struct Inspector {
  ControlStore& control;
  StateStore& state;
  CounterStore& counters;
  ScheduleStore& schedule;
  Clock& clock;

  std::expected<std::string, InspectError> inspect(const ObjectId& object,
                                                   std::span<const std::uint32_t> ids,
                                                   std::int64_t day_seconds,
                                                   std::int64_t grace_ms) const;
};
}  // namespace tiering::agent
