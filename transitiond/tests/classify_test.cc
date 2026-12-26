// SPDX-License-Identifier: LGPL-2.1-or-later

#include "daemon/classify.h"

#include <asm-generic/errno.h>
#include <gtest/gtest.h>

#include <cerrno>

#include "tiering/transition.h"

namespace rgw::tier::transition {

TEST(Classify, ErrnoMapping) {
  ASSERT_EQ(static_cast<int>(map_errno(-ENOENT)),
            static_cast<int>(tiering::TransitionOutcome::kNotFound));
  ASSERT_EQ(static_cast<int>(map_errno(-kErrNoSuchBucket)),
            static_cast<int>(tiering::TransitionOutcome::kNotFound));
  ASSERT_EQ(static_cast<int>(map_errno(-EAGAIN)),
            static_cast<int>(tiering::TransitionOutcome::kRetryable));
  ASSERT_EQ(static_cast<int>(map_errno(-EBUSY)),
            static_cast<int>(tiering::TransitionOutcome::kRetryable));
  ASSERT_EQ(static_cast<int>(map_errno(-ETIMEDOUT)),
            static_cast<int>(tiering::TransitionOutcome::kRetryable));
  ASSERT_EQ(static_cast<int>(map_errno(-EINTR)),
            static_cast<int>(tiering::TransitionOutcome::kRetryable));
  ASSERT_EQ(static_cast<int>(map_errno(-ENOTCONN)),
            static_cast<int>(tiering::TransitionOutcome::kRetryable));
  ASSERT_EQ(static_cast<int>(map_errno(-ECONNREFUSED)),
            static_cast<int>(tiering::TransitionOutcome::kRetryable));
  ASSERT_EQ(static_cast<int>(map_errno(-ESHUTDOWN)),
            static_cast<int>(tiering::TransitionOutcome::kRetryable));
  ASSERT_EQ(static_cast<int>(map_errno(-kErrBusyResharding)),
            static_cast<int>(tiering::TransitionOutcome::kRetryable));
  ASSERT_EQ(static_cast<int>(map_errno(-EINVAL)),
            static_cast<int>(tiering::TransitionOutcome::kInternalError));
  ASSERT_EQ(static_cast<int>(map_errno(-ENOTSUP)),
            static_cast<int>(tiering::TransitionOutcome::kUnsupported));
  ASSERT_EQ(static_cast<int>(map_errno(-EOPNOTSUPP)),
            static_cast<int>(tiering::TransitionOutcome::kUnsupported));
  ASSERT_EQ(static_cast<int>(map_errno(-EACCES)),
            static_cast<int>(tiering::TransitionOutcome::kInternalError));
  ASSERT_EQ(static_cast<int>(map_errno(-EPERM)),
            static_cast<int>(tiering::TransitionOutcome::kInternalError));
  ASSERT_EQ(static_cast<int>(map_errno(-EIO)),
            static_cast<int>(tiering::TransitionOutcome::kInternalError));
}

TEST(Classify, CompletesWithRealTag) {
  auto res = classify_native_result(0, true);
  ASSERT_EQ(static_cast<int>(res.outcome),
            static_cast<int>(tiering::TransitionOutcome::kCompleted));
  ASSERT_EQ(res.error_code, 0);
  ASSERT_EQ(static_cast<int>(res.decision), static_cast<int>(NativeDecision::Ok));
  ASSERT_EQ(native_decision_to_string(NativeDecision::Ok), "rc_ok");
}

TEST(Classify, ReportsUnfencedSuccessAsUnknown) {
  auto res = classify_native_result(0, false);
  ASSERT_EQ(static_cast<int>(res.outcome), static_cast<int>(tiering::TransitionOutcome::kUnknown));
  ASSERT_EQ(res.error_code, 0);
  ASSERT_EQ(static_cast<int>(res.decision), static_cast<int>(NativeDecision::OkUnfenced));
  ASSERT_EQ(native_decision_to_string(NativeDecision::OkUnfenced), "rc_ok_unfenced");
}

TEST(Classify, CancellationMeansStale) {
  for (bool tag : {true, false}) {
    auto res = classify_native_result(-ECANCELED, tag);
    ASSERT_EQ(static_cast<int>(res.outcome), static_cast<int>(tiering::TransitionOutcome::kStale));
    ASSERT_EQ(res.error_code, -125);
    ASSERT_EQ(static_cast<int>(res.decision), static_cast<int>(NativeDecision::Canceled));
    ASSERT_EQ(native_decision_to_string(res.decision), "rc_canceled");
  }
}

TEST(Classify, NativeMissingMeansUnknown) {
  for (bool tag : {true, false}) {
    auto res = classify_native_result(-ENOENT, tag);
    ASSERT_EQ(static_cast<int>(res.outcome),
              static_cast<int>(tiering::TransitionOutcome::kUnknown));
    ASSERT_EQ(res.error_code, -2);
    ASSERT_EQ(static_cast<int>(res.decision), static_cast<int>(NativeDecision::Enoent));
    ASSERT_EQ(native_decision_to_string(res.decision), "rc_enoent");
    ASSERT_FALSE(res.outcome == tiering::TransitionOutcome::kNotFound);
  }
}

TEST(Classify, RetriesTransientErrors) {
  const int retryables[] = {-EAGAIN,   -EBUSY,        -ETIMEDOUT, -EINTR,
                            -ENOTCONN, -ECONNREFUSED, -ESHUTDOWN, -2300};
  for (int r : retryables) {
    for (bool tag : {true, false}) {
      auto res = classify_native_result(r, tag);
      ASSERT_EQ(static_cast<int>(res.outcome),
                static_cast<int>(tiering::TransitionOutcome::kRetryable));
      ASSERT_EQ(res.error_code, r);
      ASSERT_EQ(static_cast<int>(res.decision), static_cast<int>(NativeDecision::Retryable));
      ASSERT_EQ(native_decision_to_string(res.decision), "rc_retryable");
    }
  }
}

TEST(Classify, DistinguishesUnsupportedFromInternal) {
  for (int r : {-ENOTSUP, -EOPNOTSUPP}) {
    for (bool tag : {true, false}) {
      auto res = classify_native_result(r, tag);
      ASSERT_EQ(static_cast<int>(res.outcome),
                static_cast<int>(tiering::TransitionOutcome::kUnsupported));
      ASSERT_EQ(res.error_code, r);
      ASSERT_EQ(static_cast<int>(res.decision), static_cast<int>(NativeDecision::Error));
      ASSERT_EQ(native_decision_to_string(res.decision), "rc_error");
    }
  }
  for (int r : {-EINVAL, -EACCES, -EIO, -2002, 5}) {
    for (bool tag : {true, false}) {
      auto res = classify_native_result(r, tag);
      ASSERT_EQ(static_cast<int>(res.outcome),
                static_cast<int>(tiering::TransitionOutcome::kInternalError));
      ASSERT_EQ(res.error_code, r);
      ASSERT_EQ(static_cast<int>(res.decision), static_cast<int>(NativeDecision::Error));
      ASSERT_EQ(native_decision_to_string(res.decision), "rc_error");
    }
  }
}

TEST(Classify, NormalizesMissingShard) {
  ASSERT_EQ(normalize_index_read_error(-ENOENT), -EAGAIN);
  ASSERT_EQ(normalize_index_read_error(0), 0);
  ASSERT_EQ(normalize_index_read_error(-EIO), -EIO);
  ASSERT_EQ(normalize_index_read_error(-EAGAIN), -EAGAIN);
  ASSERT_EQ(normalize_index_read_error(-2002), -2002);

  for (int r = -200; r <= 200; ++r) {
    for (bool tag : {true, false}) {
      auto res = classify_native_result(r, tag);
      ASSERT_FALSE(res.outcome == tiering::TransitionOutcome::kNotFound);
    }
  }
  for (int r : {-2002, -2300}) {
    for (bool tag : {true, false}) {
      auto res = classify_native_result(r, tag);
      ASSERT_FALSE(res.outcome == tiering::TransitionOutcome::kNotFound);
    }
  }
}

TEST(Classify, RejectsPositiveReturnCodes) {
  const int retryables[] = {EINTR,     EAGAIN,    EBUSY,        ENOTCONN,
                            ESHUTDOWN, ETIMEDOUT, ECONNREFUSED, kErrBusyResharding};
  for (int r : retryables) {
    for (bool tag : {true, false}) {
      auto res = classify_native_result(r, tag);
      ASSERT_EQ(static_cast<int>(res.outcome),
                static_cast<int>(tiering::TransitionOutcome::kInternalError));
      ASSERT_EQ(res.error_code, r);
      ASSERT_EQ(static_cast<int>(res.decision), static_cast<int>(NativeDecision::Error));
      ASSERT_EQ(native_decision_to_string(res.decision), "rc_error");
    }
    for (bool tag : {true, false}) {
      auto res = classify_native_result(-r, tag);
      ASSERT_EQ(static_cast<int>(res.outcome),
                static_cast<int>(tiering::TransitionOutcome::kRetryable));
      ASSERT_EQ(res.error_code, -r);
      ASSERT_EQ(static_cast<int>(res.decision), static_cast<int>(NativeDecision::Retryable));
      ASSERT_EQ(native_decision_to_string(res.decision), "rc_retryable");
    }
  }
}

}  // namespace rgw::tier::transition
