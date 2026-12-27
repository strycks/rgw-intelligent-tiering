// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/agent/job.h"

#include <cstddef>
#include <cstdint>
#include <format>
#include <functional>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <utility>

#include "tiering/error.h"
#include "tiering/policy.h"

namespace tiering::agent {
std::string Job::inflight_key() const {
  std::string out;
  auto integer = [&](std::uint64_t value, int width) {
    while (width > 0) {
      --width;
      out.push_back(static_cast<char>(value >> (width * 8)));
    }
  };
  auto field = [&](std::string_view bytes) {
    integer(bytes.size(), 4);
    out.append(bytes);
  };
  field(bucket.tenant);
  field(bucket.instance);
  integer(shard_version, 8);
  integer(shard, 8);
  field(key);
  return out;
}

std::string key_to_hex(std::string_view key) {
  constexpr std::string_view kDigits = "0123456789abcdef";
  std::string out;
  out.reserve(2 * key.size());
  for (unsigned char c : key) {
    out.push_back(kDigits[c >> 4]);
    out.push_back(kDigits[c & 15]);
  }
  return out;
}

std::string new_job_id(const std::function<std::uint64_t()>& random) {
  return std::format("{:016x}", random());
}

std::string new_job_id() {
  return new_job_id([] {
    std::random_device source;
    return std::uniform_int_distribution<std::uint64_t>{}(source);
  });
}

Result<std::int64_t> gc_day(std::int64_t today, std::string_view inflight_key, std::int64_t after,
                            std::int64_t spread) {
  if (after < 1 || spread < 1) {
    return fail(ErrorKind::kInvalid, "invalid afterDays or spreadDays");
  }
  std::uint64_t hash = 14695981039346656037ULL;
  for (unsigned char byte : inflight_key) {
    hash = (hash ^ byte) * 1099511628211ULL;
  }
  auto first = add_days(today, after);
  if (!first) {
    return first;
  }
  return add_days(*first, static_cast<std::int64_t>(hash % static_cast<std::uint64_t>(spread)));
}

std::optional<InflightSet::Reservation> InflightSet::reserve(Job job) {
  auto key = job.inflight_key();
  const std::scoped_lock lock(state_->mutex);
  auto [it, inserted] = state_->keys.insert(std::move(key));
  if (!inserted) {
    return std::nullopt;
  }
  return Reservation(state_, it, std::move(job));
}

std::size_t InflightSet::size() const {
  const std::scoped_lock lock(state_->mutex);
  return state_->keys.size();
}

InflightSet::Reservation::~Reservation() {
  if (state_) {
    const std::scoped_lock lock(state_->mutex);
    state_->keys.erase(key_);
  }
}

InflightSet::Reservation& InflightSet::Reservation::operator=(Reservation&& other) noexcept {
  Reservation previous(std::move(*this));
  state_ = std::move(other.state_);
  key_ = other.key_;
  job_ = std::move(other.job_);
  return *this;
}
}  // namespace tiering::agent
