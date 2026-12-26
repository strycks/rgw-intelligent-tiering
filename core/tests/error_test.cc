// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/error.h"

#include <gtest/gtest.h>

#include <array>
#include <cerrno>

#include "tiering/store_error.h"

namespace tiering {
namespace {

TEST(StoreError, ClassifiesPositiveErrnosByOperation) {
  using enum ErrorKind;
  for (const int code : {ENOENT, EAGAIN, EBUSY, ENOMEM, EPERM, EACCES, EINVAL, E2BIG, EOPNOTSUPP}) {
    SCOPED_TRACE(code);
    auto expected = kPermanent;
    if (code == ENOENT) {
      expected = kNotFound;
    } else if (code == EAGAIN || code == EBUSY || code == ENOMEM) {
      expected = kTransient;
    }
    EXPECT_EQ(read_error_kind(code), expected);
    EXPECT_EQ(write_error_kind(code), expected);
    EXPECT_EQ(compare_error_kind(code), expected);
  }
  for (const int code : {999, EIO, ENOTCONN, EEXIST, ETIMEDOUT, ECANCELED}) {
    SCOPED_TRACE(code);
    EXPECT_EQ(read_error_kind(code), code == ETIMEDOUT ? kTransient : kPermanent);
    EXPECT_EQ(write_error_kind(code), kUnknownOutcome);
    EXPECT_EQ(compare_error_kind(code), code == ECANCELED ? kConflict : kUnknownOutcome);
  }
}

TEST(StoreError, FailedComparisonOverridesOtherWriteErrors) {
  const std::array mixed{-EIO, -ECANCELED};
  EXPECT_EQ(write_errno(0, mixed), ECANCELED);
  EXPECT_EQ(write_errno(-EIO, mixed), ECANCELED);
  EXPECT_EQ(write_errno(-ETIMEDOUT, std::array{-ECANCELED, -EIO}), ECANCELED);
  EXPECT_EQ(write_errno(-ETIMEDOUT, std::array{-EIO}), ETIMEDOUT);
  EXPECT_EQ(write_errno(0, std::array{0, -EBUSY, -EIO}), EBUSY);
  EXPECT_EQ(write_errno(0, std::array{0, 0}), 0);
  EXPECT_EQ(write_error_kind(write_errno(-ECANCELED, {})), ErrorKind::kUnknownOutcome);
}

TEST(StoreError, StatsOnlyAfterAmbiguousVersionOverflow) {
  int calls = 0;
  int status = 0;
  auto stat = [&] {
    ++calls;
    return status;
  };
  EXPECT_TRUE(classify_remove_if_version(0, stat));
  EXPECT_TRUE(classify_remove_if_version(ENOENT, stat));
  auto check = [&](int code, ErrorKind kind, int expected_code) {
    const int before = calls;
    const auto result = classify_remove_if_version(code, stat);
    EXPECT_EQ(calls - before, code == EOVERFLOW ? 1 : 0);
    ASSERT_FALSE(result);
    if (kind != ErrorKind::kConflict) {
      EXPECT_EQ(result.error().message,
                code == EOVERFLOW ? "stat_schedule_oid" : "remove_schedule_oid");
    }
    EXPECT_EQ(result.error().kind, kind);
    EXPECT_EQ(result.error().code, expected_code);
  };
  check(ERANGE, ErrorKind::kConflict, ERANGE);
  check(EIO, ErrorKind::kUnknownOutcome, EIO);
  EXPECT_EQ(calls, 0);
  check(EOVERFLOW, ErrorKind::kConflict, EOVERFLOW);
  status = ENOENT;
  EXPECT_TRUE(classify_remove_if_version(EOVERFLOW, stat));
  EXPECT_EQ(calls, 2);
  status = ETIMEDOUT;
  check(EOVERFLOW, ErrorKind::kTransient, ETIMEDOUT);
  status = EACCES;
  check(EOVERFLOW, ErrorKind::kPermanent, EACCES);
  EXPECT_EQ(calls, 4);
}

TEST(Error, FailKeepsKindCodeAndMessage) {
  const Result<int> result = fail(ErrorKind::kTransient, "read timed out", ETIMEDOUT);

  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().kind, ErrorKind::kTransient);
  EXPECT_EQ(result.error().code, ETIMEDOUT);
  EXPECT_EQ(result.error().message, "read timed out");
}

}  // namespace
}  // namespace tiering
