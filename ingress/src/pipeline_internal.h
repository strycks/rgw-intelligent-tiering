// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string_view>
#include <utility>

#include "tiering/access_event.h"
#include "tiering/error.h"
#include "tiering/ingress/pipeline.h"
#include "tiering/ingress/retry.h"

namespace tiering::ingress::detail {

inline constexpr std::size_t kRecvBufferSize = kAccessEventMaxPacketSize + 256;

// For noexcept internal cleanup only; do not pass arbitrary throwing callbacks.
class ScopeExit {
 public:
  explicit ScopeExit(std::function<void()> fn) noexcept : fn_(std::move(fn)) {}

  ~ScopeExit() {
    if (fn_) {
      fn_();
    }
  }

  ScopeExit(const ScopeExit&) = delete;
  ScopeExit& operator=(const ScopeExit&) = delete;
  ScopeExit(ScopeExit&&) = delete;
  ScopeExit& operator=(ScopeExit&&) = delete;

 private:
  std::function<void()> fn_;
};

inline std::uint64_t sum_batch_delta(const DeltaBatch& batch) noexcept {
  std::uint64_t total = 0;
  for (const auto& [id, entry] : batch) {
    (void)id;
    if (entry.count > 0) {
      total = saturating_add(total, static_cast<std::uint64_t>(entry.count));
    }
  }
  return total;
}

inline std::string_view classify_sink_error(ErrorKind kind) noexcept {
  switch (kind) {
    case ErrorKind::kPermanent:
      return "permanent";
    case ErrorKind::kUnknownOutcome:
      return "unknown_outcome";
    default:
      return "unclassified";
  }
}

}  // namespace tiering::ingress::detail
