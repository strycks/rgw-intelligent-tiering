// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <string>
#include <string_view>

#include "tiering/error.h"
#include "tiering/rados_names.h"

namespace tiering::ingress {

inline constexpr std::int64_t kMaxSafeMs = std::numeric_limits<std::int64_t>::max() / 1'000'000;
inline constexpr std::int64_t kMaxSafeSeconds =
    std::numeric_limits<std::int64_t>::max() / 1'000'000'000;
inline constexpr std::size_t kMaxUnixSocketPathLength = 108;
inline constexpr std::size_t kMaxIngressIdFileBytes = 64;

struct Config {
  std::string ingress_id_file = "/etc/rgw-tiering/ingress-id";
  std::string socket_path = "/run/rgw-tiering/access.sock";
  std::string lock_path = "/run/rgw-tiering/ingress.lock";
  int worker_shard_cnt = 4;
  int max_identity_bytes = 4096;
  std::int64_t event_queue_capacity = 1024;
  std::int64_t flush_queue_capacity = 1;
  std::int64_t flush_interval_ms = 5000;
  std::int64_t active_max_keys = 4096;
  std::int64_t active_max_identity_bytes = 4194304;
  std::int64_t batch_max_keys = 256;
  std::int64_t batch_max_bytes = 1048576;
  std::int64_t retry_base_ms = 100;
  std::int64_t retry_max_ms = 5000;
  int handoff_max_attempts = 100;
  std::int64_t handoff_max_elapsed_ms = 60000;
  int control_max_attempts = 5;
  std::int64_t control_max_elapsed_ms = 10000;
  int counter_read_max_attempts = 5;
  std::int64_t counter_read_max_elapsed_ms = 10000;
  int counter_set_max_attempts = 5;
  std::int64_t counter_set_max_elapsed_ms = 10000;
  int counter_cas_conflict_max_attempts = 5;
  int schedule_max_attempts = 3;
  std::int64_t schedule_max_elapsed_ms = 10000;
  std::int64_t shutdown_grace_ms = 10000;
  std::string ceph_cluster = "ceph";
  std::string ceph_conf = "/etc/ceph/ceph.conf";
  std::string ceph_identity;
  std::string keyring_path;
  std::string state_pool = "tiering-state";
  std::string control_pool = "tiering-control";
  std::string counter_pool = "tiering-cnt";
  std::string schedule_pool = "tiering-schedule";
  std::string base_namespace = "tiering-v1";
  std::int64_t rados_osd_op_timeout_seconds = 0;
  std::int64_t rados_mon_op_timeout_seconds = 5;

  // Populated at startup from ingress_id_file and tiering.mode.
  std::uint32_t ingress_id = 0;
  std::int64_t day_seconds = kDefaultDaySeconds;
  std::string namespace_name = "tiering-v1-d86400";

  Result<void> validate() const;
  Result<void> load_ingress_id();

  std::chrono::nanoseconds flush_interval() const noexcept {
    return std::chrono::milliseconds(flush_interval_ms);
  }

  std::chrono::nanoseconds shutdown_grace() const noexcept {
    return std::chrono::milliseconds(shutdown_grace_ms);
  }

  std::chrono::nanoseconds retry_base() const noexcept {
    return std::chrono::milliseconds(retry_base_ms);
  }

  std::chrono::nanoseconds retry_max() const noexcept {
    return std::chrono::milliseconds(retry_max_ms);
  }

  std::chrono::nanoseconds handoff_max_elapsed() const noexcept {
    return std::chrono::milliseconds(handoff_max_elapsed_ms);
  }

  std::chrono::nanoseconds control_max_elapsed() const noexcept {
    return std::chrono::milliseconds(control_max_elapsed_ms);
  }

  std::chrono::nanoseconds counter_read_max_elapsed() const noexcept {
    return std::chrono::milliseconds(counter_read_max_elapsed_ms);
  }

  std::chrono::nanoseconds counter_set_max_elapsed() const noexcept {
    return std::chrono::milliseconds(counter_set_max_elapsed_ms);
  }

  std::chrono::nanoseconds schedule_max_elapsed() const noexcept {
    return std::chrono::milliseconds(schedule_max_elapsed_ms);
  }
};

// Strictly parses a positive ingress ID (1..4294967295) with at most one trailing newline.
Result<std::uint32_t> parse_ingress_id(std::string_view data);

// Parses and validates a strict JSON configuration document.
Result<Config> parse_config(std::string_view text);

// Reads, parses, and validates a strict JSON configuration file.
Result<Config> load_config(const std::filesystem::path& path);

}  // namespace tiering::ingress
