// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <string>

namespace tiering::agent {
class PendingCache {
 public:
  explicit PendingCache(std::size_t capacity = 65536) : capacity_(capacity) {}

  std::optional<std::uint64_t> get(const std::string& key, std::uint64_t now_ms) {
    std::lock_guard lock(mutex_);
    auto it = leases_.find(key);
    if (it != leases_.end()) {
      if (it->second > now_ms) {
        return it->second;
      }
      leases_.erase(it);
    }
    return std::nullopt;
  }

  void put(const std::string& key, std::uint64_t lease, std::uint64_t now_ms) {
    std::lock_guard lock(mutex_);
    if (lease <= now_ms) {
      leases_.erase(key);
      return;
    }
    if (leases_.size() >= capacity_) {
      std::erase_if(leases_, [now_ms](const auto& item) { return item.second <= now_ms; });
    }
    // A shorter lease must replace the old one even at capacity.
    if (leases_.size() < capacity_ || leases_.contains(key)) {
      leases_[key] = lease;
    }
  }

  void erase(const std::string& key) {
    std::lock_guard lock(mutex_);
    leases_.erase(key);
  }

 private:
  std::mutex mutex_;
  std::size_t capacity_;
  std::map<std::string, std::uint64_t> leases_;
};
}  // namespace tiering::agent
