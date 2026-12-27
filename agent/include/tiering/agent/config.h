// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include "tiering/error.h"
#include "tiering/policy.h"

namespace tiering::agent {
// Parsed and validated agent configuration. Durations are stored as raw integer counts matching the
// JSON schema and exposed via chrono helper accessors below.
struct Config {
  std::string ceph_cluster = "ceph";
  std::string ceph_conf;
  std::string ceph_identity;
  std::string keyring_path;
  std::string state_pool;
  std::string control_pool;
  std::string counter_pool;
  std::string schedule_pool;
  std::string base_namespace = "tiering-v1";
  std::string ingress_ids_file;
  std::string transition_socket;
  std::int64_t rados_osd_op_timeout_seconds = 30;
  std::int64_t rados_mon_op_timeout_seconds = 5;
  std::int64_t transition_dial_timeout_ms = 5000;
  std::int64_t discover_rpc_timeout_ms = 10000;
  std::int64_t transition_rpc_timeout_ms = 1800000;
  std::int64_t lease_ms = 3600000;
  std::int64_t transition_max_attempts = 3;
  std::int64_t transition_requeue_delay_ms = 60000;
  std::int64_t transition_lane_size = 1;
  std::int64_t transition_lane_capacity = 64;
  std::int64_t retry_base_ms = 200;
  std::int64_t retry_max_ms = 5000;
  std::int64_t worker_count = 2;
  std::int64_t queue_capacity = 64;
  std::int64_t scheduler_tick_ms = 60000;
  std::int64_t scheduler_relist_interval_ms = 0;
  std::int64_t schedule_page_size = 256;
  std::int64_t close_grace_ms = 600000;
  std::int64_t reconcile_ops_per_sec = 100;
  std::int64_t metrics_interval_ms = 10000;
  std::int64_t shutdown_grace_ms = 30000;
  std::int64_t gc_after_days = 1;
  std::int64_t gc_spread_days = 7;
  std::int64_t dispatch_rate_per_sec = 200;
  std::int64_t transitiond_breaker_failures = 5;
  std::int64_t transitiond_breaker_open_base_ms = 1000;
  std::int64_t transitiond_breaker_open_max_ms = 60000;
  std::int64_t holdoff_base_ms = 10000;
  std::int64_t holdoff_max_ms = 600000;
  std::int64_t holdoff_max_entries = 100000;
  std::int64_t drop_log_interval_ms = 60000;
  std::int64_t drop_log_full_per_interval = 20;
  std::int64_t scheduler_scan_concurrency = 8;
  std::int64_t schedule_reap_workers = 4;
  std::int64_t schedule_reap_ops_per_sec = 100;
  std::int64_t schedule_reap_queue_capacity = 262144;
  std::int64_t agent_shard_count = 1;
  std::int64_t agent_shard_index = 0;
  Policy policy;

  std::chrono::milliseconds transition_dial_timeout() const noexcept {
    return std::chrono::milliseconds(transition_dial_timeout_ms);
  }

  std::chrono::milliseconds discover_rpc_timeout() const noexcept {
    return std::chrono::milliseconds(discover_rpc_timeout_ms);
  }

  std::chrono::milliseconds transition_rpc_timeout() const noexcept {
    return std::chrono::milliseconds(transition_rpc_timeout_ms);
  }

  std::chrono::milliseconds lease() const noexcept { return std::chrono::milliseconds(lease_ms); }

  std::chrono::milliseconds transition_requeue_delay() const noexcept {
    return std::chrono::milliseconds(transition_requeue_delay_ms);
  }

  std::chrono::milliseconds retry_base() const noexcept {
    return std::chrono::milliseconds(retry_base_ms);
  }

  std::chrono::milliseconds retry_max() const noexcept {
    return std::chrono::milliseconds(retry_max_ms);
  }

  std::chrono::milliseconds scheduler_tick() const noexcept {
    return std::chrono::milliseconds(scheduler_tick_ms);
  }

  std::chrono::milliseconds scheduler_relist_interval() const noexcept {
    return std::chrono::milliseconds(scheduler_relist_interval_ms);
  }

  std::chrono::milliseconds close_grace() const noexcept {
    return std::chrono::milliseconds(close_grace_ms);
  }

  std::chrono::milliseconds metrics_interval() const noexcept {
    return std::chrono::milliseconds(metrics_interval_ms);
  }

  std::chrono::milliseconds shutdown_grace() const noexcept {
    return std::chrono::milliseconds(shutdown_grace_ms);
  }

  std::chrono::milliseconds transitiond_breaker_open_base() const noexcept {
    return std::chrono::milliseconds(transitiond_breaker_open_base_ms);
  }

  std::chrono::milliseconds transitiond_breaker_open_max() const noexcept {
    return std::chrono::milliseconds(transitiond_breaker_open_max_ms);
  }

  std::chrono::milliseconds holdoff_base() const noexcept {
    return std::chrono::milliseconds(holdoff_base_ms);
  }

  std::chrono::milliseconds holdoff_max() const noexcept {
    return std::chrono::milliseconds(holdoff_max_ms);
  }

  std::chrono::milliseconds drop_log_interval() const noexcept {
    return std::chrono::milliseconds(drop_log_interval_ms);
  }
};

// Parses and validates the full agent configuration file.
Result<Config> load_config(const std::filesystem::path& path);
// Parses and validates the minimal configuration needed to read or write cluster day_seconds.
Result<Config> load_mode_config(const std::filesystem::path& path);
// Checks day-length constraints that depend on the cluster's effective day_seconds value.
Result<void> validate_day_seconds(const Config& config, std::int64_t day_seconds);
// Reads unique canonical ingress IDs in [1, UINT32_MAX], preserving file order for counter sums.
Result<std::vector<std::uint32_t>> parse_ingress_ids(const std::filesystem::path& path);

namespace config_detail {
// Declarative table of integer configuration bounds shared by validation and JSON type errors.
struct Range {
  std::string_view name;
  std::int64_t Config::* member;
  std::int64_t minimum;
  std::int64_t maximum;
  bool for_mode = false;
};

inline constexpr Range kRanges[] = {
    {"rados_osd_op_timeout_seconds", &Config::rados_osd_op_timeout_seconds, 1, 600, true},
    {"rados_mon_op_timeout_seconds", &Config::rados_mon_op_timeout_seconds, 1, 600, true},
    {"transition_dial_timeout_ms", &Config::transition_dial_timeout_ms, 100, 60000},
    {"discover_rpc_timeout_ms", &Config::discover_rpc_timeout_ms, 100, 600000},
    {"transition_rpc_timeout_ms", &Config::transition_rpc_timeout_ms, 1000, 86400000},
    {"lease_ms", &Config::lease_ms, 1001, 86400000},
    {"transition_requeue_delay_ms", &Config::transition_requeue_delay_ms, 1000, 86399999},
    {"transition_max_attempts", &Config::transition_max_attempts, 1, 20},
    {"transition_lane_size", &Config::transition_lane_size, 1, 256},
    {"transition_lane_capacity", &Config::transition_lane_capacity, 1, 65536},
    {"retry_base_ms", &Config::retry_base_ms, 1, 60000},
    {"retry_max_ms", &Config::retry_max_ms, 1, 600000},
    {"worker_count", &Config::worker_count, 1, 256},
    {"queue_capacity", &Config::queue_capacity, 1, 65536},
    {"scheduler_tick_ms", &Config::scheduler_tick_ms, 100, 86400000},
    {"scheduler_relist_interval_ms", &Config::scheduler_relist_interval_ms, 0, 86400000},
    {"schedule_page_size", &Config::schedule_page_size, 1, 10000},
    {"close_grace_ms", &Config::close_grace_ms, 1000, std::numeric_limits<std::int64_t>::max()},
    {"reconcile_ops_per_sec", &Config::reconcile_ops_per_sec, 1, 100000},
    {"metrics_interval_ms", &Config::metrics_interval_ms, 100, 3600000},
    {"shutdown_grace_ms", &Config::shutdown_grace_ms, 0, 600000},
    {"gc_after_days", &Config::gc_after_days, 1, 3650},
    {"gc_spread_days", &Config::gc_spread_days, 1, 365},
    {"dispatch_rate_per_sec", &Config::dispatch_rate_per_sec, 0, 100000},
    {"transitiond_breaker_failures", &Config::transitiond_breaker_failures, 0, 1000},
    {"transitiond_breaker_open_base_ms", &Config::transitiond_breaker_open_base_ms, 100, 600000},
    {"transitiond_breaker_open_max_ms", &Config::transitiond_breaker_open_max_ms, 100, 3600000},
    {"holdoff_base_ms", &Config::holdoff_base_ms, 1000, 3600000},
    {"holdoff_max_ms", &Config::holdoff_max_ms, 1000, 86400000},
    {"holdoff_max_entries", &Config::holdoff_max_entries, 0, 10000000},
    {"drop_log_interval_ms", &Config::drop_log_interval_ms, 1000, 3600000},
    {"drop_log_full_per_interval", &Config::drop_log_full_per_interval, 0, 1000000},
    {"scheduler_scan_concurrency", &Config::scheduler_scan_concurrency, 1, 256},
    {"schedule_reap_workers", &Config::schedule_reap_workers, 1, 256},
    {"schedule_reap_ops_per_sec", &Config::schedule_reap_ops_per_sec, 0, 100000},
    {"schedule_reap_queue_capacity", &Config::schedule_reap_queue_capacity, 1, 4194304},
    {"agent_shard_count", &Config::agent_shard_count, 1, 65536},
    {"agent_shard_index", &Config::agent_shard_index, 0, 65535},
};
}  // namespace config_detail
}  // namespace tiering::agent
