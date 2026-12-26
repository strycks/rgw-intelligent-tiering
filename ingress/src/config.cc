// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/ingress/config.h"

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <filesystem>
#include <format>
#include <fstream>
#include <ios>
#include <limits>
#include <sstream>
#include <string>
#include <string_view>

#include "tiering/error.h"
#include "tiering/rados_names.h"
#include "tiering/strict_json.h"

namespace tiering::ingress {
namespace {

bool is_absolute_path(std::string_view path) noexcept {
  return !path.empty() && path.front() == '/';
}

Result<void> validate_positive_ms(std::string_view field, std::int64_t ms) {
  if (ms <= 0) {
    return fail(ErrorKind::kInvalid, std::format("{} must be positive", field));
  }
  if (ms > kMaxSafeMs) {
    return fail(ErrorKind::kInvalid,
                std::format("{} exceeds maximum safe duration ({} ms)", field, kMaxSafeMs));
  }
  return {};
}

Result<void> validate_non_negative_seconds(std::string_view field, std::int64_t sec) {
  if (sec < 0) {
    return fail(ErrorKind::kInvalid, std::format("{} cannot be negative", field));
  }
  if (sec > kMaxSafeSeconds) {
    return fail(ErrorKind::kInvalid, std::format("{} exceeds maximum safe duration in seconds ({})",
                                                 field, kMaxSafeSeconds));
  }
  return {};
}

}  // namespace

Result<std::uint32_t> parse_ingress_id(std::string_view data) {
  if (data.empty()) {
    return fail(ErrorKind::kInvalid, "empty ingress id file");
  }
  if (data.size() > kMaxIngressIdFileBytes) {
    return fail(ErrorKind::kInvalid, "ingress id file exceeds 64 bytes limit");
  }

  std::string_view s = data;
  if (s.back() == '\n') {
    s.remove_suffix(1);
  }
  if (s.find_first_of("\r\n\t ") != std::string_view::npos) {
    return fail(ErrorKind::kInvalid,
                "ingress id file contains illegal whitespace or multiple lines");
  }
  if (s.empty()) {
    return fail(ErrorKind::kInvalid, "empty ingress id content");
  }

  const auto parsed = parse_canonical_uint64(
      s, 1, static_cast<std::uint64_t>(std::numeric_limits<std::uint32_t>::max()));
  if (!parsed) {
    return fail(ErrorKind::kInvalid, std::format("invalid ingress id: {}", parsed.error().message));
  }
  return static_cast<std::uint32_t>(*parsed);
}

Result<Config> parse_config(std::string_view text) {
  const auto doc = parse_strict_json(text);
  if (!doc) {
    return std::unexpected(doc.error());
  }

  Config cfg;
  const auto fields =
      JsonFields(*doc)
          .optional("ingress_id_file", cfg.ingress_id_file)
          .optional("socket_path", cfg.socket_path)
          .optional("lock_path", cfg.lock_path)
          .optional("worker_shard_cnt", cfg.worker_shard_cnt)
          .optional("max_identity_bytes", cfg.max_identity_bytes)
          .optional("event_queue_capacity", cfg.event_queue_capacity)
          .optional("flush_queue_capacity", cfg.flush_queue_capacity)
          .optional("flush_interval_ms", cfg.flush_interval_ms)
          .optional("active_max_keys", cfg.active_max_keys)
          .optional("active_max_identity_bytes", cfg.active_max_identity_bytes)
          .optional("batch_max_keys", cfg.batch_max_keys)
          .optional("batch_max_bytes", cfg.batch_max_bytes)
          .optional("retry_base_ms", cfg.retry_base_ms)
          .optional("retry_max_ms", cfg.retry_max_ms)
          .optional("handoff_max_attempts", cfg.handoff_max_attempts)
          .optional("handoff_max_elapsed_ms", cfg.handoff_max_elapsed_ms)
          .optional("control_max_attempts", cfg.control_max_attempts)
          .optional("control_max_elapsed_ms", cfg.control_max_elapsed_ms)
          .optional("counter_read_max_attempts", cfg.counter_read_max_attempts)
          .optional("counter_read_max_elapsed_ms", cfg.counter_read_max_elapsed_ms)
          .optional("counter_set_max_attempts", cfg.counter_set_max_attempts)
          .optional("counter_set_max_elapsed_ms", cfg.counter_set_max_elapsed_ms)
          .optional("counter_cas_conflict_max_attempts", cfg.counter_cas_conflict_max_attempts)
          .optional("schedule_max_attempts", cfg.schedule_max_attempts)
          .optional("schedule_max_elapsed_ms", cfg.schedule_max_elapsed_ms)
          .optional("shutdown_grace_ms", cfg.shutdown_grace_ms)
          .optional("ceph_cluster", cfg.ceph_cluster)
          .optional("ceph_conf", cfg.ceph_conf)
          .optional("ceph_identity", cfg.ceph_identity)
          .optional("keyring_path", cfg.keyring_path)
          .optional("state_pool", cfg.state_pool)
          .optional("control_pool", cfg.control_pool)
          .optional("counter_pool", cfg.counter_pool)
          .optional("schedule_pool", cfg.schedule_pool)
          .optional("base_namespace", cfg.base_namespace)
          .optional("rados_osd_op_timeout_seconds", cfg.rados_osd_op_timeout_seconds)
          .optional("rados_mon_op_timeout_seconds", cfg.rados_mon_op_timeout_seconds)
          .finish();
  if (!fields) {
    return std::unexpected(fields.error());
  }

  if (const auto valid = cfg.validate(); !valid) {
    return std::unexpected(valid.error());
  }
  return cfg;
}

Result<Config> load_config(const std::filesystem::path& path) {
  std::ifstream file(path, std::ios::binary);
  if (!file) {
    const int err = errno;
    return fail(ErrorKind::kInvalid,
                std::format("read config file {}: {}", path.string(), std::strerror(err)), err);
  }
  std::ostringstream buffer;
  buffer << file.rdbuf();
  if (file.bad()) {
    const int err = errno;
    return fail(ErrorKind::kInvalid,
                std::format("read config file {}: {}", path.string(), std::strerror(err)), err);
  }
  return parse_config(buffer.str());
}

Result<void> Config::validate() const {
  if (!is_absolute_path(ingress_id_file)) {
    return fail(ErrorKind::kInvalid, "ingress_id_file must be an absolute path");
  }
  if (!is_absolute_path(socket_path)) {
    return fail(ErrorKind::kInvalid, "socket_path must be an absolute path");
  }
  if (socket_path.size() >= kMaxUnixSocketPathLength) {
    return fail(ErrorKind::kInvalid, "socket_path exceeds Linux AF_UNIX limit (108 bytes)");
  }
  if (!is_absolute_path(lock_path)) {
    return fail(ErrorKind::kInvalid, "lock_path must be an absolute path");
  }
  if (worker_shard_cnt < 1 || worker_shard_cnt > 256) {
    return fail(ErrorKind::kInvalid,
                std::format("worker_shard_cnt ({}) must be in range 1..256", worker_shard_cnt));
  }
  if (max_identity_bytes < 1 || max_identity_bytes > 4096) {
    return fail(ErrorKind::kInvalid, std::format("max_identity_bytes ({}) must be in range 1..4096",
                                                 max_identity_bytes));
  }
  if (event_queue_capacity <= 0) {
    return fail(ErrorKind::kInvalid, "event_queue_capacity must be positive");
  }
  if (flush_queue_capacity <= 0) {
    return fail(ErrorKind::kInvalid, "flush_queue_capacity must be positive");
  }
  if (const auto r = validate_positive_ms("flush_interval_ms", flush_interval_ms); !r) {
    return r;
  }
  if (active_max_keys <= 0) {
    return fail(ErrorKind::kInvalid, "active_max_keys must be positive");
  }
  if (active_max_identity_bytes <= 0) {
    return fail(ErrorKind::kInvalid, "active_max_identity_bytes must be positive");
  }
  if (active_max_identity_bytes < max_identity_bytes) {
    return fail(ErrorKind::kInvalid,
                "active_max_identity_bytes must be at least max_identity_bytes");
  }
  if (batch_max_keys <= 0) {
    return fail(ErrorKind::kInvalid, "batch_max_keys must be positive");
  }
  if (batch_max_bytes <= 0) {
    return fail(ErrorKind::kInvalid, "batch_max_bytes must be positive");
  }
  if (batch_max_bytes < max_identity_bytes) {
    return fail(ErrorKind::kInvalid, "batch_max_bytes must be at least max_identity_bytes");
  }
  if (const auto r = validate_positive_ms("retry_base_ms", retry_base_ms); !r) {
    return r;
  }
  if (const auto r = validate_positive_ms("retry_max_ms", retry_max_ms); !r) {
    return r;
  }
  if (retry_max_ms < retry_base_ms) {
    return fail(ErrorKind::kInvalid, "retry_max_ms must be >= retry_base_ms");
  }
  if (handoff_max_attempts < 1) {
    return fail(ErrorKind::kInvalid, "handoff_max_attempts must be >= 1");
  }
  if (const auto r = validate_positive_ms("handoff_max_elapsed_ms", handoff_max_elapsed_ms); !r) {
    return r;
  }
  if (control_max_attempts < 1) {
    return fail(ErrorKind::kInvalid, "control_max_attempts must be >= 1");
  }
  if (const auto r = validate_positive_ms("control_max_elapsed_ms", control_max_elapsed_ms); !r) {
    return r;
  }
  if (counter_read_max_attempts < 1) {
    return fail(ErrorKind::kInvalid, "counter_read_max_attempts must be >= 1");
  }
  if (const auto r =
          validate_positive_ms("counter_read_max_elapsed_ms", counter_read_max_elapsed_ms);
      !r) {
    return r;
  }
  if (counter_set_max_attempts < 1) {
    return fail(ErrorKind::kInvalid, "counter_set_max_attempts must be >= 1");
  }
  if (const auto r = validate_positive_ms("counter_set_max_elapsed_ms", counter_set_max_elapsed_ms);
      !r) {
    return r;
  }
  if (counter_cas_conflict_max_attempts < 1 || counter_cas_conflict_max_attempts > 100) {
    return fail(ErrorKind::kInvalid,
                std::format("counter_cas_conflict_max_attempts ({}) must be in range 1..100",
                            counter_cas_conflict_max_attempts));
  }
  if (schedule_max_attempts < 1) {
    return fail(ErrorKind::kInvalid, "schedule_max_attempts must be >= 1");
  }
  if (const auto r = validate_positive_ms("schedule_max_elapsed_ms", schedule_max_elapsed_ms); !r) {
    return r;
  }
  if (const auto r = validate_positive_ms("shutdown_grace_ms", shutdown_grace_ms); !r) {
    return r;
  }
  if (ceph_cluster.empty()) {
    return fail(ErrorKind::kInvalid, "ceph_cluster must not be empty");
  }
  if (!is_absolute_path(ceph_conf)) {
    return fail(ErrorKind::kInvalid, "ceph_conf must be an absolute path");
  }
  if (ceph_identity == "CHANGE-ME") {
    return fail(ErrorKind::kInvalid, "ceph_identity cannot be placeholder CHANGE-ME");
  }
  if (keyring_path == "CHANGE-ME") {
    return fail(ErrorKind::kInvalid, "keyring_path cannot be placeholder CHANGE-ME");
  }
  if (state_pool.empty()) {
    return fail(ErrorKind::kInvalid, "state_pool must not be empty");
  }
  if (counter_pool.empty()) {
    return fail(ErrorKind::kInvalid, "counter_pool must not be empty");
  }
  if (schedule_pool.empty()) {
    return fail(ErrorKind::kInvalid, "schedule_pool must not be empty");
  }
  if (control_pool.empty()) {
    return fail(ErrorKind::kInvalid, "control_pool must not be empty");
  }
  if (control_pool == state_pool || control_pool == counter_pool || control_pool == schedule_pool) {
    return fail(ErrorKind::kInvalid,
                "control_pool must differ from state_pool, counter_pool and schedule_pool");
  }
  if (const auto r = validate_base_namespace(base_namespace); !r) {
    return r;
  }
  if (const auto r = validate_non_negative_seconds("rados_osd_op_timeout_seconds",
                                                   rados_osd_op_timeout_seconds);
      !r) {
    return r;
  }
  if (const auto r = validate_non_negative_seconds("rados_mon_op_timeout_seconds",
                                                   rados_mon_op_timeout_seconds);
      !r) {
    return r;
  }
  return {};
}

Result<void> Config::load_ingress_id() {
  std::ifstream file(ingress_id_file, std::ios::binary);
  if (!file) {
    const int err = errno;
    return fail(ErrorKind::kInvalid,
                std::format("open ingress_id_file {}: {}", ingress_id_file, std::strerror(err)),
                err);
  }
  std::string buffer(kMaxIngressIdFileBytes + 1, '\0');
  file.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
  const auto count = file.gcount();
  if (file.bad()) {
    const int err = errno;
    return fail(ErrorKind::kInvalid,
                std::format("read ingress_id_file {}: {}", ingress_id_file, std::strerror(err)),
                err);
  }
  buffer.resize(static_cast<std::size_t>(count));

  const auto parsed = parse_ingress_id(buffer);
  if (!parsed) {
    return std::unexpected(parsed.error());
  }
  ingress_id = *parsed;
  return {};
}

}  // namespace tiering::ingress
