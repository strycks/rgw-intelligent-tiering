// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/agent/config.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <format>
#include <fstream>
#include <limits>
#include <nlohmann/json.hpp>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_set>
#include <utility>
#include <vector>

#include "tiering/error.h"
#include "tiering/policy.h"
#include "tiering/policy_json.h"
#include "tiering/rados_names.h"
#include "tiering/strict_json.h"

namespace tiering::agent {
namespace {
Result<void> check_path(std::string_view name, const std::string& path) {
  std::error_code ec;
  if (path.empty() || path.contains('\0') || !std::filesystem::exists(path, ec)) {
    return fail(ErrorKind::kInvalid, std::format("{} file does not exist: {}", name, path));
  }
  return {};
}

Result<void> check_lease(const Config& c) {
  if (c.lease_ms <= c.discover_rpc_timeout_ms) {
    return fail(ErrorKind::kInvalid, "lease_ms must be greater than discover_rpc_timeout_ms");
  }
  if (c.lease_ms <= c.transition_rpc_timeout_ms) {
    return fail(ErrorKind::kInvalid, "lease_ms must be greater than transition_rpc_timeout_ms");
  }
  return {};
}

Result<void> validate(const Config& c, bool mode) {
  if (c.ceph_cluster.empty()) {
    return fail(ErrorKind::kInvalid, "ceph_cluster must not be empty");
  }
  if (auto r = check_path("ceph_conf", c.ceph_conf); !r) {
    return r;
  }
  if (!c.ceph_identity.starts_with("client.")) {
    return fail(ErrorKind::kInvalid, "ceph_identity must start with 'client.'");
  }
  if (auto r = check_path("keyring_path", c.keyring_path); !r) {
    return r;
  }
  if (c.state_pool.empty()) {
    return fail(ErrorKind::kInvalid, "state_pool is required");
  }
  if (auto r = validate_base_namespace(c.base_namespace); !r) {
    return r;
  }
  for (const auto& range : config_detail::kRanges) {
    if (mode && !range.for_mode) {
      continue;
    }
    const auto value = c.*range.member;
    if (value < range.minimum || value > range.maximum) {
      if (range.member == &Config::transition_requeue_delay_ms) {
        return fail(ErrorKind::kInvalid, "transition_requeue_delay_ms must be 1000..lease_ms-1");
      }
      if (range.member == &Config::scheduler_relist_interval_ms) {
        return fail(ErrorKind::kInvalid,
                    "scheduler_relist_interval_ms must be 0 or 1000..86400000");
      }
      return fail(ErrorKind::kInvalid,
                  std::format("{} must be {}..{}", range.name, range.minimum, range.maximum));
    }
  }
  if (mode) {
    return {};
  }
  if (c.counter_pool.empty()) {
    return fail(ErrorKind::kInvalid, "counter_pool is required");
  }
  if (c.schedule_pool.empty()) {
    return fail(ErrorKind::kInvalid, "schedule_pool is required");
  }
  if (c.control_pool.empty()) {
    return fail(ErrorKind::kInvalid, "control_pool is required");
  }
  if (c.control_pool == c.counter_pool || c.control_pool == c.schedule_pool ||
      c.control_pool == c.state_pool) {
    return fail(ErrorKind::kInvalid,
                "control_pool must differ from state_pool, counter_pool and schedule_pool");
  }
  if (auto r = check_path("ingress_ids_file", c.ingress_ids_file); !r) {
    return r;
  }
  if (!c.transition_socket.starts_with('/')) {
    return fail(ErrorKind::kInvalid, "transition_socket must be an absolute path");
  }
  if (auto r = check_lease(c); !r) {
    return r;
  }
  if (c.transition_requeue_delay_ms >= c.lease_ms) {
    return fail(ErrorKind::kInvalid, "transition_requeue_delay_ms must be 1000..lease_ms-1");
  }
  if (c.retry_max_ms < c.retry_base_ms) {
    return fail(ErrorKind::kInvalid, "retry_max_ms must be >= retry_base_ms");
  }
  if (c.scheduler_relist_interval_ms != 0 && c.scheduler_relist_interval_ms < 1000) {
    return fail(ErrorKind::kInvalid, "scheduler_relist_interval_ms must be 0 or 1000..86400000");
  }
  if (c.transitiond_breaker_open_max_ms < c.transitiond_breaker_open_base_ms) {
    return fail(ErrorKind::kInvalid,
                "transitiond_breaker_open_max_ms must be >= transitiond_breaker_open_base_ms");
  }
  if (c.holdoff_max_ms < c.holdoff_base_ms) {
    return fail(ErrorKind::kInvalid, "holdoff_max_ms must be >= holdoff_base_ms");
  }
  if (c.agent_shard_index >= c.agent_shard_count) {
    return fail(ErrorKind::kInvalid, "agent_shard_index must be 0..agent_shard_count-1");
  }
  return validate_policy(c.policy);
}

Result<Config> load(const std::filesystem::path& path, bool mode) {
  std::ifstream input(path);
  std::ostringstream buffer;
  if (!input || !(buffer << input.rdbuf())) {
    return fail(ErrorKind::kInvalid, std::format("cannot read config {}", path.string()));
  }
  const auto document = parse_strict_json(buffer.view());
  if (!document) {
    return std::unexpected(document.error());
  }
  Config c;
  JsonFields fields(*document);
  fields.optional("ceph_cluster", c.ceph_cluster);
  fields.optional("ceph_conf", c.ceph_conf);
  fields.optional("ceph_identity", c.ceph_identity);
  fields.optional("keyring_path", c.keyring_path);
  fields.optional("state_pool", c.state_pool);
  fields.optional("control_pool", c.control_pool);
  fields.optional("counter_pool", c.counter_pool);
  fields.optional("schedule_pool", c.schedule_pool);
  fields.optional("base_namespace", c.base_namespace);
  fields.optional("ingress_ids_file", c.ingress_ids_file);
  fields.optional("transition_socket", c.transition_socket);
  for (const auto& range : config_detail::kRanges) {
    fields.optional(range.name, c.*range.member);
  }
  nlohmann::json policy = nlohmann::json::object();
  if (mode) {
    fields.optional("policy", policy);
  } else {
    fields.required("policy", policy);
  }
  if (auto result = fields.finish(); !result) {
    return std::unexpected(result.error());
  }
  auto parsed = parse_policy(policy);
  if (!parsed) {
    return std::unexpected(parsed.error());
  }
  c.policy = std::move(*parsed);
  if (auto valid = validate(c, mode); !valid) {
    return std::unexpected(valid.error());
  }
  return c;
}

// Match strings.TrimSpace, including the non-ASCII Unicode White_Space characters.
std::string_view trim(std::string_view line) {
  constexpr std::string_view kSpaces[] = {
      " ",      "\t",     "\r",     "\v",     "\f",     "\u0085", "\u00a0", "\u1680",
      "\u2000", "\u2001", "\u2002", "\u2003", "\u2004", "\u2005", "\u2006", "\u2007",
      "\u2008", "\u2009", "\u200a", "\u2028", "\u2029", "\u202f", "\u205f", "\u3000"};
  std::size_t before = 0;
  do {
    before = line.size();
    for (auto space : kSpaces) {
      while (line.starts_with(space)) {
        line.remove_prefix(space.size());
      }
      while (line.ends_with(space)) {
        line.remove_suffix(space.size());
      }
    }
  } while (line.size() != before);
  return line;
}
}  // namespace

Result<Config> load_config(const std::filesystem::path& path) { return load(path, false); }
Result<Config> load_mode_config(const std::filesystem::path& path) { return load(path, true); }

Result<void> validate_day_seconds(const Config& c, std::int64_t day_seconds) {
  if (day_seconds < kMinDaySeconds || day_seconds > kMaxDaySeconds) {
    return fail(ErrorKind::kInvalid, "invalid day_seconds");
  }
  const auto day_ms = day_seconds * 1000;
  if (c.close_grace_ms < 1000 || c.close_grace_ms >= day_ms) {
    return fail(ErrorKind::kInvalid, "close_grace_ms must be at least 1000 and shorter than a day");
  }
  if (c.scheduler_tick_ms > day_ms) {
    return fail(ErrorKind::kInvalid, "scheduler_tick_ms exceeds a day");
  }
  return check_lease(c);
}

Result<std::vector<std::uint32_t>> parse_ingress_ids(const std::filesystem::path& path) {
  std::ifstream input(path);
  if (!input) {
    return fail(ErrorKind::kInvalid, std::format("cannot open ingress IDs file {}", path.string()));
  }
  std::vector<std::uint32_t> ids;
  std::unordered_set<std::uint32_t> seen;
  // Go's scanner needs room for the delimiter even on the final unterminated line.
  std::array<char, 65536> buffer{};
  std::size_t number = 0;
  while (input.getline(buffer.data(), buffer.size())) {
    ++number;
    const auto length = static_cast<std::size_t>(input.gcount() - (input.eof() ? 0 : 1));
    const auto line = trim({buffer.data(), length});
    if (line.empty() || line.starts_with('#')) {
      continue;
    }
    const auto parsed = parse_canonical_uint64(line, 1, std::numeric_limits<std::uint32_t>::max());
    if (!parsed) {
      return fail(ErrorKind::kInvalid, std::format("invalid ingress ID at line {}", number));
    }
    const auto id = static_cast<std::uint32_t>(*parsed);
    if (!seen.insert(id).second) {
      return fail(ErrorKind::kInvalid,
                  std::format("duplicate ingress ID {} at line {}", id, number));
    }
    ids.push_back(id);
  }
  if (input.bad() || !input.eof()) {
    return fail(ErrorKind::kInvalid,
                std::format("cannot read ingress ID line {} within 64 KiB", number + 1));
  }
  if (ids.empty()) {
    return fail(ErrorKind::kInvalid, "no valid ingress IDs");
  }
  return ids;
}
}  // namespace tiering::agent
