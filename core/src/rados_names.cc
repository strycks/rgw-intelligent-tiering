// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/rados_names.h"

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <string>
#include <string_view>
#include <system_error>

#include "tiering/error.h"

namespace tiering {

std::uint32_t djb32(std::string_view data) noexcept {
  std::uint32_t h = 5381;
  for (const char ch : data) {
    h = h * 33U + static_cast<std::uint8_t>(ch);
  }
  return h;
}

std::string worker_input(std::string_view tenant, std::string_view bucket_instance,
                         std::string_view storage_key) {
  std::string out;
  out.reserve(tenant.size() + 1 + bucket_instance.size() + 1 + storage_key.size());
  out.append(tenant);
  out.push_back('.');
  out.append(bucket_instance);
  out.push_back('.');
  out.append(storage_key);
  return out;
}

int worker_id(std::uint32_t worker_hash, int worker_count) noexcept {
  if (worker_count <= 0) {
    return 0;
  }
  return static_cast<int>(static_cast<std::uint64_t>(worker_hash) %
                          static_cast<std::uint64_t>(worker_count));
}

std::uint64_t object_shard_id(std::uint32_t object_hash, std::uint64_t num_shards) noexcept {
  if (num_shards == 0) {
    return 0;
  }
  return static_cast<std::uint64_t>(object_hash) % num_shards;
}

std::string control_oid(std::string_view tenant, std::string_view bucket_instance) {
  std::string out;
  out.reserve(tenant.size() + 1 + bucket_instance.size());
  out.append(tenant);
  out.push_back('.');
  out.append(bucket_instance);
  return out;
}

std::string state_oid(std::string_view tenant, std::string_view bucket_instance,
                      std::uint64_t shard_version, std::uint64_t shard_number) {
  std::string out;
  out.reserve(tenant.size() + bucket_instance.size() + 48);
  out.append(tenant);
  out.push_back('.');
  out.append(bucket_instance);
  out.push_back('.');
  out.append(std::to_string(shard_version));
  out.push_back('.');
  out.append(std::to_string(shard_number));
  return out;
}

std::string counter_oid(std::string_view tenant, std::string_view bucket_instance,
                        std::uint64_t shard_version, std::uint32_t ingress_id,
                        std::uint64_t shard_number) {
  std::string out;
  out.reserve(tenant.size() + bucket_instance.size() + 64);
  out.append(tenant);
  out.push_back('.');
  out.append(bucket_instance);
  out.push_back('.');
  out.append(std::to_string(shard_version));
  out.push_back('.');
  out.append(std::to_string(ingress_id));
  out.push_back('.');
  out.append(std::to_string(shard_number));
  return out;
}

Result<std::string> schedule_oid(std::int64_t day, std::string_view tenant,
                                 std::string_view bucket_instance, std::uint64_t shard_version,
                                 std::uint64_t shard_number) {
  if (day < 0) {
    return fail(ErrorKind::kInvalid, "day index cannot be negative");
  }
  std::string out;
  out.reserve(tenant.size() + bucket_instance.size() + 72);
  out.append(std::to_string(day));
  out.push_back('.');
  out.append(tenant);
  out.push_back('.');
  out.append(bucket_instance);
  out.push_back('.');
  out.append(std::to_string(shard_version));
  out.push_back('.');
  out.append(std::to_string(shard_number));
  return out;
}

Result<std::int64_t> day_index(std::int64_t unix_seconds, std::int64_t day_seconds) {
  if (unix_seconds < 0) {
    return fail(ErrorKind::kInvalid, "unix seconds cannot be negative");
  }
  if (day_seconds < kMinDaySeconds || day_seconds > kMaxDaySeconds) {
    return fail(ErrorKind::kInvalid, "day_seconds must be in [1, 86400]");
  }
  return unix_seconds / day_seconds;
}

Result<std::int64_t> parse_canonical_int64(std::string_view s) {
  const auto parsed = parse_canonical_uint64(
      s, 0, static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()));
  if (!parsed) {
    return std::unexpected(parsed.error());
  }
  return static_cast<std::int64_t>(*parsed);
}

Result<std::uint64_t> parse_canonical_uint64(std::string_view s, std::uint64_t min,
                                             std::uint64_t max) {
  if (s.empty()) {
    return fail(ErrorKind::kInvalid, "empty numeric string");
  }
  if (s.size() > 1 && s[0] == '0') {
    return fail(ErrorKind::kInvalid, "leading zero in numeric string");
  }
  for (const char ch : s) {
    if (ch < '0' || ch > '9') {
      return fail(ErrorKind::kInvalid, "non-digit character in numeric string");
    }
  }
  std::uint64_t value = 0;
  const char* begin = s.data();
  const char* end = begin + s.size();
  const auto [ptr, ec] = std::from_chars(begin, end, value, 10);
  if (ec != std::errc{} || ptr != end) {
    return fail(ErrorKind::kInvalid, "numeric overflow");
  }
  if (value < min || value > max) {
    return fail(ErrorKind::kInvalid, "numeric value out of bounds");
  }
  return value;
}

Result<std::int64_t> parse_day_seconds(std::string_view s) {
  const auto parsed = parse_canonical_uint64(s, static_cast<std::uint64_t>(kMinDaySeconds),
                                             static_cast<std::uint64_t>(kMaxDaySeconds));
  if (!parsed) {
    return std::unexpected(parsed.error());
  }
  return static_cast<std::int64_t>(*parsed);
}

Result<void> validate_base_namespace(std::string_view base) {
  if (base.empty() || base.size() > 63) {
    return fail(ErrorKind::kInvalid, "base namespace length must be in [1, 63]");
  }
  const auto is_alnum_lower = [](char ch) {
    return (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9');
  };
  if (!is_alnum_lower(base[0])) {
    return fail(ErrorKind::kInvalid, "base namespace must start with lowercase letter or digit");
  }
  for (std::size_t i = 1; i < base.size(); ++i) {
    if (!is_alnum_lower(base[i]) && base[i] != '-') {
      return fail(ErrorKind::kInvalid, "base namespace contains invalid character");
    }
  }
  return {};
}

std::string effective_namespace(std::string_view base, std::int64_t day_seconds) {
  std::string out;
  out.reserve(base.size() + 2 + 20);
  out.append(base);
  out.append("-d");
  out.append(std::to_string(day_seconds));
  return out;
}

}  // namespace tiering
