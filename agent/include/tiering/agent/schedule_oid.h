// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <string>
#include <string_view>

#include "tiering/error.h"
#include "tiering/identity.h"
#include "tiering/rados_names.h"

namespace tiering::agent {

struct ScheduleOid {
  std::string raw;
  std::int64_t day = 0;
  BucketId bucket;
  std::uint64_t shard_version = 0;
  std::uint64_t shard = 0;
};

// Parses `day.tenant.bucket_instance.version.shard`. The tenant may be empty and the bucket
// instance may contain dots, so the first two and last two dots delimit the fixed fields.
inline Result<ScheduleOid> parse_schedule_oid(std::string_view oid) {
  const std::size_t first_dot = oid.find('.');
  if (first_dot == std::string_view::npos) {
    return fail(ErrorKind::kInvalid, "invalid schedule oid: expected at least 5 tokens");
  }
  const std::size_t second_dot = oid.find('.', first_dot + 1);
  if (second_dot == std::string_view::npos) {
    return fail(ErrorKind::kInvalid, "invalid schedule oid: expected at least 5 tokens");
  }
  const std::size_t last_dot = oid.rfind('.');
  if (last_dot <= second_dot) {
    return fail(ErrorKind::kInvalid, "invalid schedule oid: expected at least 5 tokens");
  }
  const std::size_t prev_dot = oid.rfind('.', last_dot - 1);
  if (prev_dot <= second_dot) {
    return fail(ErrorKind::kInvalid, "invalid schedule oid: expected at least 5 tokens");
  }

  const auto day = parse_canonical_int64(oid.substr(0, first_dot));
  if (!day) {
    return fail(ErrorKind::kInvalid, "invalid schedule oid: invalid day token");
  }

  const std::string_view tenant = oid.substr(first_dot + 1, second_dot - first_dot - 1);
  const std::string_view bucket_instance = oid.substr(second_dot + 1, prev_dot - second_dot - 1);
  if (bucket_instance.empty()) {
    return fail(ErrorKind::kInvalid, "invalid schedule oid: empty bucket instance token");
  }

  constexpr auto kMaxUint64 = std::numeric_limits<std::uint64_t>::max();
  const auto shard_version =
      parse_canonical_uint64(oid.substr(prev_dot + 1, last_dot - prev_dot - 1), 0, kMaxUint64);
  if (!shard_version) {
    return fail(ErrorKind::kInvalid, "invalid schedule oid: invalid shard version");
  }

  const auto shard = parse_canonical_uint64(oid.substr(last_dot + 1), 0, kMaxUint64);
  if (!shard) {
    return fail(ErrorKind::kInvalid, "invalid schedule oid: invalid shard number");
  }

  return ScheduleOid{
      .raw = std::string(oid),
      .day = *day,
      .bucket = {.tenant = std::string(tenant), .instance = std::string(bucket_instance)},
      .shard_version = *shard_version,
      .shard = *shard,
  };
}

}  // namespace tiering::agent
