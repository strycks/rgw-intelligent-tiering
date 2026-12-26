// SPDX-License-Identifier: LGPL-2.1-or-later

#include "classify.h"

#include <asm-generic/errno.h>

#include <cerrno>
#include <string>
#include <string_view>

#include "tiering/transition.h"

namespace rgw::tier::transition {

std::string canonical_storage_class(std::string_view sc) {
  if (sc.empty()) {
    return "STANDARD";
  }
  return std::string(sc);
}

tiering::TransitionOutcome map_errno(int err_code) noexcept {
  // Normalize positive error codes to negative if necessary
  int code = err_code > 0 ? -err_code : err_code;

  if (code == -ENOENT || code == -kErrNoSuchBucket) {
    return tiering::TransitionOutcome::kNotFound;
  }
  if (code == -EAGAIN || code == -EBUSY || code == -ETIMEDOUT || code == -EINTR ||
      code == -ENOTCONN || code == -ECONNREFUSED || code == -ESHUTDOWN ||
      code == -kErrBusyResharding) {
    return tiering::TransitionOutcome::kRetryable;
  }
  if (code == -EINVAL) {
    // Request parameters were already validated by the daemon;
    // an unexpected EINVAL from Ceph indicates internal misconfiguration.
    return tiering::TransitionOutcome::kInternalError;
  }
  if (code == -ENOTSUP || code == -EOPNOTSUPP) {
    return tiering::TransitionOutcome::kUnsupported;
  }
  if (code == -EACCES || code == -EPERM) {
    return tiering::TransitionOutcome::kInternalError;
  }
  return tiering::TransitionOutcome::kInternalError;
}

bool is_retryable(int err_code) noexcept {
  return map_errno(err_code) == tiering::TransitionOutcome::kRetryable;
}

// COMPLETED after native call only when r == 0 AND pre-check observed real ID tag;
// Ceph 21.2.1 and later report cancellation if publication loses the tag comparison.
NativeClassification classify_native_result(int r, bool id_tag_real) noexcept {
  // 1: r == 0 && id_tag_real -> COMPLETED, 0, rc_ok
  if (r == 0 && id_tag_real) {
    return {tiering::TransitionOutcome::kCompleted, 0, NativeDecision::Ok};
  }

  // 2: r == 0 && !id_tag_real -> UNKNOWN, 0, rc_ok_unfenced
  if (r == 0 && !id_tag_real) {
    return {tiering::TransitionOutcome::kUnknown, 0, NativeDecision::OkUnfenced};
  }

  // 3: r == -ECANCELED -> STALE, -125, rc_canceled
  if (r == -ECANCELED) {
    return {tiering::TransitionOutcome::kStale, -ECANCELED, NativeDecision::Canceled};
  }

  // 4: r == -ENOENT -> UNKNOWN, -2, rc_enoent
  if (r == -ENOENT) {
    return {tiering::TransitionOutcome::kUnknown, -ENOENT, NativeDecision::Enoent};
  }

  // 5: r < 0 && is_retryable(r) -> RETRYABLE, r, rc_retryable.
  // is_retryable() normalizes positive codes, so the sign check keeps r > 0 out of this row (row
  // 7).
  if (r < 0 && is_retryable(r)) {
    return {tiering::TransitionOutcome::kRetryable, r, NativeDecision::Retryable};
  }

  // 6: r == -ENOTSUP || r == -EOPNOTSUPP -> UNSUPPORTED, r, rc_error
  if (r == -ENOTSUP || r == -EOPNOTSUPP) {
    return {tiering::TransitionOutcome::kUnsupported, r, NativeDecision::Error};
  }

  // 7: remaining (including r > 0) -> INTERNAL_ERROR, r, rc_error
  return {tiering::TransitionOutcome::kInternalError, r, NativeDecision::Error};
}

std::string_view native_decision_to_string(NativeDecision d) noexcept {
  switch (d) {
    case NativeDecision::Ok:
      return "rc_ok";
    case NativeDecision::OkUnfenced:
      return "rc_ok_unfenced";
    case NativeDecision::Canceled:
      return "rc_canceled";
    case NativeDecision::Enoent:
      return "rc_enoent";
    case NativeDecision::Retryable:
      return "rc_retryable";
    case NativeDecision::Error:
      return "rc_error";
  }
  return "rc_error";
}

int normalize_index_read_error(int r) noexcept {
  if (r == -ENOENT) {
    return -EAGAIN;
  }
  return r;
}

}  // namespace rgw::tier::transition
