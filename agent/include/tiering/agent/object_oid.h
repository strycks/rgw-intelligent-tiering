// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "tiering/identity.h"
#include "tiering/rados_names.h"

namespace tiering::agent {
struct StateOid {
  BucketId bucket;
  std::uint64_t shard_version;
  std::uint64_t shard;
};

struct CounterOid {
  StateOid state;
  std::uint32_t ingress;
};

inline std::optional<BucketId> parse_control_oid(std::string_view oid) {
  const auto dot = oid.find('.');
  if (dot == oid.npos || dot + 1 == oid.size()) {
    return std::nullopt;
  }
  return BucketId{std::string(oid.substr(0, dot)), std::string(oid.substr(dot + 1))};
}

namespace detail {
// Only the fixed suffix can be split from the right. Even numeric tokens can be part of B.
inline std::optional<std::uint64_t> pop_number(std::string_view& oid) {
  const auto dot = oid.rfind('.');
  if (dot == oid.npos) {
    return std::nullopt;
  }
  auto value = parse_canonical_uint64(oid.substr(dot + 1), 0, UINT64_MAX);
  oid = oid.substr(0, dot);
  if (!value) {
    return std::nullopt;
  }
  return *value;
}
}  // namespace detail

inline std::optional<StateOid> parse_state_oid(std::string_view oid) {
  auto shard = detail::pop_number(oid);
  auto version = detail::pop_number(oid);
  auto bucket = parse_control_oid(oid);
  if (!bucket || !version || !shard) {
    return std::nullopt;
  }
  return StateOid{*bucket, *version, *shard};
}

inline std::optional<CounterOid> parse_counter_oid(std::string_view oid) {
  auto shard = detail::pop_number(oid);
  auto ingress = detail::pop_number(oid);
  auto version = detail::pop_number(oid);
  auto bucket = parse_control_oid(oid);
  if (!bucket || !version || !shard || !ingress || *ingress == 0 || *ingress > UINT32_MAX) {
    return std::nullopt;
  }
  return CounterOid{{*bucket, *version, *shard}, static_cast<std::uint32_t>(*ingress)};
}
}  // namespace tiering::agent
