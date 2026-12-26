// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once
#include <cstdint>

#include "tiering/error.h"
#include "tiering/rados_names.h"

namespace tiering::agent {
inline Result<std::int64_t> closed_day(std::int64_t now_seconds, std::int64_t grace_ms,
                                       std::int64_t day_seconds) {
  const auto grace = grace_ms / 1000;
  if (grace_ms < 0 || now_seconds < grace) {
    return fail(ErrorKind::kInvalid, "negative time after subtracting close grace");
  }
  return day_index(now_seconds - grace, day_seconds).transform([](auto day) { return day - 1; });
}
}  // namespace tiering::agent
