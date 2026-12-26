// SPDX-License-Identifier: LGPL-2.1-or-later

#ifndef RGW_TIER_TRANSITION_DAEMON_CLASSIFY_H_
#define RGW_TIER_TRANSITION_DAEMON_CLASSIFY_H_

#include <cstdint>
#include <string>
#include <string_view>

#include "tiering/transition.h"

namespace rgw::tier::transition {

// Mirror of RGW error constants from rgw_common.h.
// Checked against the linked RGW headers in sal_index.cc.
inline constexpr int kErrNoSuchBucket = 2002;
inline constexpr int kErrBusyResharding = 2300;

// Canonicalizes storage class name: empty string represents "STANDARD".
std::string canonical_storage_class(std::string_view sc);

// Maps errno (negative integer or positive RGW error code) to wire Outcome.
tiering::TransitionOutcome map_errno(int err_code) noexcept;

// Checks whether an errno represents a transient, retryable condition.
bool is_retryable(int err_code) noexcept;

struct DiscoveredSnapshot {
  uint64_t mtime_ns{0};
  uint64_t olh_epoch{0};
  uint64_t size{0};
  std::string storage_class;
  bool id_tag_real{false};
  bool is_current{false};
};

// Classification of the native transition return code. No post-check.
enum class NativeDecision : uint8_t { Ok, OkUnfenced, Canceled, Enoent, Retryable, Error };

struct NativeClassification {
  tiering::TransitionOutcome outcome{tiering::TransitionOutcome::kInternalError};
  int32_t error_code{0};
  NativeDecision decision{NativeDecision::Error};
};

NativeClassification classify_native_result(int r, bool id_tag_real) noexcept;

std::string_view native_decision_to_string(NativeDecision d) noexcept;

// -ENOENT from an index listing I/O error (shard object missing) becomes -EAGAIN; other values
// unchanged.
int normalize_index_read_error(int r) noexcept;

}  // namespace rgw::tier::transition

#endif  // RGW_TIER_TRANSITION_DAEMON_CLASSIFY_H_
