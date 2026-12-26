// SPDX-License-Identifier: LGPL-2.1-or-later

#include "inflight.h"

#include <cstddef>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "tiering/transition_protocol.h"

namespace rgw::tier::transition {

InflightSet::Guard::Guard(InflightSet* set, std::string key) : set_(set), key_(std::move(key)) {}

InflightSet::Guard::~Guard() { release(); }

InflightSet::Guard::Guard(Guard&& other) noexcept : set_(other.set_), key_(std::move(other.key_)) {
  other.set_ = nullptr;
}

InflightSet::Guard& InflightSet::Guard::operator=(Guard&& other) noexcept {
  if (this != &other) {
    release();
    set_ = other.set_;
    key_ = std::move(other.key_);
    other.set_ = nullptr;
  }
  return *this;
}

void InflightSet::Guard::release() noexcept {
  if (set_) {
    set_->erase_key(key_);
    set_ = nullptr;
    key_.clear();
  }
}

std::optional<InflightSet::Guard> InflightSet::try_acquire(std::string key) {
  std::lock_guard<std::mutex> lock(mu_);
  auto [it, inserted] = keys_.insert(key);
  if (!inserted) {
    return std::nullopt;
  }
  return Guard(this, std::move(key));
}

std::optional<InflightSet::Guard> InflightSet::try_acquire(std::string_view tenant,
                                                           std::string_view bucket_instance_id,
                                                           std::string_view storage_key_K) {
  auto canon = tiering::canonical_inflight_key(tenant, bucket_instance_id, storage_key_K);
  if (!canon) {
    return std::nullopt;
  }
  return try_acquire(std::move(*canon));
}

void InflightSet::erase_key(const std::string& key) {
  std::lock_guard<std::mutex> lock(mu_);
  keys_.erase(key);
}

size_t InflightSet::size() const {
  std::lock_guard<std::mutex> lock(mu_);
  return keys_.size();
}

}  // namespace rgw::tier::transition
