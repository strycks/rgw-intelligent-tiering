// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/store_error.h"

#include <cerrno>
#include <functional>
#include <span>

#include "tiering/error.h"

namespace tiering {

ErrorKind write_error_kind(int code) noexcept {
  switch (code) {
    case ENOENT:
      return ErrorKind::kNotFound;
    case EAGAIN:
    case EBUSY:
    case ENOMEM:
      return ErrorKind::kTransient;
    case EPERM:
    case EACCES:
    case EINVAL:
    case E2BIG:
    case EOPNOTSUPP:
      return ErrorKind::kPermanent;
    default:
      return ErrorKind::kUnknownOutcome;
  }
}

ErrorKind compare_error_kind(int code) noexcept {
  return code == ECANCELED ? ErrorKind::kConflict : write_error_kind(code);
}

ErrorKind read_error_kind(int code) noexcept {
  if (code == ETIMEDOUT) {
    return ErrorKind::kTransient;
  }
  const auto kind = write_error_kind(code);
  return kind == ErrorKind::kUnknownOutcome ? ErrorKind::kPermanent : kind;
}

int write_errno(int result, std::span<const int> comparisons) noexcept {
  for (int status : comparisons) {
    if (status == -ECANCELED) {
      return ECANCELED;
    }
    if (result == 0 && status < 0) {
      result = status;
    }
  }
  return result < 0 ? -result : 0;
}

Result<void> classify_remove_if_version(int code, const std::function<int()>& stat) {
  if (code == 0 || code == ENOENT) {
    return {};
  }
  // RADOS also reports overflow for a missing object with user version zero.
  if (code == EOVERFLOW) {
    const int status = stat();
    if (status == ENOENT) {
      return {};
    }
    if (status != 0) {
      return fail(read_error_kind(status), "stat_schedule_oid", status);
    }
  }
  if (code == ERANGE || code == EOVERFLOW) {
    return fail(ErrorKind::kConflict, "schedule version changed", code);
  }
  return fail(write_error_kind(code), "remove_schedule_oid", code);
}

}  // namespace tiering
