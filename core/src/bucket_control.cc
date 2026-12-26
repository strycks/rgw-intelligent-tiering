// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/bucket_control.h"

#include <array>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>

#include "tiering/error.h"
#include "tiering/rados_names.h"

namespace tiering {
namespace {

bool requires_deleted_day(std::string_view status) noexcept {
  return status == kControlStatusDeleted || status == kControlStatusPurged;
}

const std::string* find_field(const std::map<std::string, std::string>& fields,
                              std::string_view key) {
  const auto it = fields.find(std::string(key));
  if (it == fields.end()) {
    return nullptr;
  }
  return &it->second;
}

}  // namespace

Result<BucketControl> parse_bucket_control(const std::map<std::string, std::string>& fields) {
  constexpr std::array<std::string_view, 5> kRequiredKeys = {
      kControlKeyBucketName,    kControlKeyShardVersion,    kControlKeyNumShards,
      kControlKeyReshardStatus, kControlKeyTargetNumShards,
  };
  for (const std::string_view key : kRequiredKeys) {
    if (find_field(fields, key) == nullptr) {
      return fail(ErrorKind::kInvalid, "missing required control field " + std::string(key));
    }
  }

  const std::string& bucket_name = *find_field(fields, kControlKeyBucketName);
  const std::string& shard_version_str = *find_field(fields, kControlKeyShardVersion);
  const std::string& num_shards_str = *find_field(fields, kControlKeyNumShards);
  const std::string& status = *find_field(fields, kControlKeyReshardStatus);
  const std::string& target_shards_str = *find_field(fields, kControlKeyTargetNumShards);

  const auto shard_version =
      parse_canonical_uint64(shard_version_str, 0, std::numeric_limits<std::uint64_t>::max());
  if (!shard_version) {
    return fail(ErrorKind::kInvalid, "invalid shard_version: " + shard_version.error().message);
  }

  const auto num_shards = parse_canonical_uint64(num_shards_str, 1, kMaxShardCount);
  if (!num_shards) {
    return fail(ErrorKind::kInvalid, "invalid num_shards: " + num_shards.error().message);
  }

  const auto target_num_shards = parse_canonical_uint64(target_shards_str, 1, kMaxShardCount);
  if (!target_num_shards) {
    return fail(ErrorKind::kInvalid,
                "invalid target_num_shards: " + target_num_shards.error().message);
  }

  std::optional<std::int64_t> deleted_day;
  const std::string* deleted_day_raw = find_field(fields, kControlKeyDeletedDay);
  if (requires_deleted_day(status)) {
    if (deleted_day_raw == nullptr) {
      return fail(ErrorKind::kInvalid, "missing required deleted_day for status " + status);
    }
    const auto parsed_day = parse_canonical_int64(*deleted_day_raw);
    if (!parsed_day) {
      return fail(ErrorKind::kInvalid, "invalid deleted_day: " + parsed_day.error().message);
    }
    deleted_day = *parsed_day;
  } else if (deleted_day_raw != nullptr) {
    return fail(ErrorKind::kInvalid, "unexpected deleted_day for status " + status);
  }

  return BucketControl{
      .bucket_name = bucket_name,
      .shard_version = *shard_version,
      .num_shards = *num_shards,
      .reshard_status = status,
      .target_num_shards = *target_num_shards,
      .deleted_day = deleted_day,
  };
}

Result<std::map<std::string, std::string>> format_bucket_control(const BucketControl& control) {
  if (control.num_shards < 1 || control.num_shards > kMaxShardCount) {
    return fail(ErrorKind::kInvalid, "num_shards out of bounds [1, 2^32]");
  }
  if (control.target_num_shards < 1 || control.target_num_shards > kMaxShardCount) {
    return fail(ErrorKind::kInvalid, "target_num_shards out of bounds [1, 2^32]");
  }

  if (requires_deleted_day(control.reshard_status)) {
    if (!control.deleted_day.has_value() || *control.deleted_day < 0) {
      return fail(ErrorKind::kInvalid,
                  "non-negative deleted_day is required for status " + control.reshard_status);
    }
  } else if (control.deleted_day.has_value()) {
    return fail(ErrorKind::kInvalid,
                "deleted_day must be unset for status " + control.reshard_status);
  }

  std::map<std::string, std::string> fields;
  fields.emplace(kControlKeyBucketName, control.bucket_name);
  fields.emplace(kControlKeyShardVersion, std::to_string(control.shard_version));
  fields.emplace(kControlKeyNumShards, std::to_string(control.num_shards));
  fields.emplace(kControlKeyReshardStatus, control.reshard_status);
  fields.emplace(kControlKeyTargetNumShards, std::to_string(control.target_num_shards));
  if (control.deleted_day.has_value()) {
    fields.emplace(kControlKeyDeletedDay, std::to_string(*control.deleted_day));
  }
  return fields;
}

}  // namespace tiering
