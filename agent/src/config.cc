// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/agent/config.h"

#include <array>
#include <cctype>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <format>
#include <fstream>
#include <limits>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_set>
#include <utility>
#include <vector>

#include "tiering/error.h"
#include "tiering/file_io.h"
#include "tiering/go_json.h"
#include "tiering/policy.h"
#include "tiering/policy_json.h"
#include "tiering/rados_names.h"
#include "tiering/strict_json.h"
#include "tiering/text.h"

namespace tiering::agent {
namespace {
Result<void> check_path(std::string_view name, const std::string& path) {
  std::error_code ec;
  if (path.empty()) {
    return fail(ErrorKind::kInvalid, std::format("{} is required", name));
  }
  if (path.contains('\0') || !std::filesystem::exists(path, ec)) {
    return fail(ErrorKind::kInvalid, std::format("{}{} does not exist: {}", name,
                                                 name == "ingress_ids_file" ? "" : " file",
                                                 go_json_dump(path, false, false).value()));
  }
  return {};
}

Result<void> check_lease(const Config& c) {
  if (c.lease_ms <= c.discover_rpc_timeout_ms) {
    return fail(ErrorKind::kInvalid,
                std::format("lease_ms ({}) must be greater than discover_rpc_timeout_ms ({})",
                            c.lease_ms, c.discover_rpc_timeout_ms));
  }
  if (c.lease_ms <= c.transition_rpc_timeout_ms) {
    return fail(ErrorKind::kInvalid,
                std::format("lease_ms ({}) must be greater than transition_rpc_timeout_ms ({})",
                            c.lease_ms, c.transition_rpc_timeout_ms));
  }
  return {};
}

Result<void> validate(const Config& c, bool mode) {
  if (auto r = check_path("ceph_conf", c.ceph_conf); !r) {
    return r;
  }
  if (!c.ceph_identity.starts_with("client.")) {
    return fail(ErrorKind::kInvalid, "ceph_identity must start with 'client.'");
  }
  if (auto r = check_path("keyring_path", c.keyring_path); !r) {
    return r;
  }
  for (const auto& range : config_detail::kRanges) {
    if (range.for_mode && (c.*range.member < range.minimum || c.*range.member > range.maximum)) {
      return fail(ErrorKind::kInvalid, std::format("{} must be between {} and {}", range.name,
                                                   range.minimum, range.maximum));
    }
  }
  if (c.state_pool.empty()) {
    return fail(ErrorKind::kInvalid, "state_pool is required");
  }
  // Mode commands only touch the mode object in state_pool and do not need the other pools.
  if (!mode) {
    if (c.counter_pool.empty()) {
      return fail(ErrorKind::kInvalid, "counter_pool is required");
    }
    if (c.schedule_pool.empty()) {
      return fail(ErrorKind::kInvalid, "schedule_pool is required");
    }
    if (c.control_pool.empty()) {
      return fail(ErrorKind::kInvalid, "control_pool is required");
    }
    // Control records share no pool with state, counters, or schedules so pool scans only see
    // objects of one kind.
    if (c.control_pool == c.counter_pool || c.control_pool == c.schedule_pool ||
        c.control_pool == c.state_pool) {
      return fail(ErrorKind::kInvalid,
                  "control_pool must differ from state_pool, counter_pool and schedule_pool");
    }
  }
  if (!validate_base_namespace(c.base_namespace)) {
    return fail(ErrorKind::kInvalid, "invalid base_namespace: invalid base namespace " +
                                         go_json_dump(c.base_namespace, false, false).value() +
                                         ": must match ^[a-z0-9][a-z0-9-]{0,62}$");
  }
  if (mode) {
    return {};
  }
  if (auto r = check_path("ingress_ids_file", c.ingress_ids_file); !r) {
    return r;
  }
  if (!c.transition_socket.starts_with('/')) {
    return fail(ErrorKind::kInvalid, "transition_socket must be an absolute path: " +
                                         go_json_dump(c.transition_socket, false, false).value());
  }

  for (const auto& range : config_detail::kRanges) {
    const auto value = c.*range.member;
    if (range.member == &Config::lease_ms) {
      if (auto r = check_lease(c); !r) {
        return r;
      }
      if (value > range.maximum) {
        return fail(ErrorKind::kInvalid, "lease_ms must be <= 86400000");
      }
    } else if (range.member == &Config::transition_requeue_delay_ms) {
      if (value < 1000 || value >= c.lease_ms) {
        return fail(ErrorKind::kInvalid, "transition_requeue_delay_ms must be 1000..lease_ms-1");
      }
    } else if (range.member == &Config::scheduler_relist_interval_ms) {
      if (value != 0 && (value < 1000 || value > range.maximum)) {
        return fail(ErrorKind::kInvalid,
                    "scheduler_relist_interval_ms must be 0 or 1000..86400000");
      }
    } else if (range.member == &Config::agent_shard_index) {
      if (value < 0 || value >= c.agent_shard_count) {
        return fail(ErrorKind::kInvalid, "agent_shard_index must be 0..agent_shard_count-1");
      }
    } else if (range.member == &Config::retry_max_ms) {
      if (value < c.retry_base_ms || value > range.maximum) {
        return fail(ErrorKind::kInvalid,
                    std::format("retry_max_ms must be {}..600000", c.retry_base_ms));
      }
    } else if (range.member == &Config::transitiond_breaker_open_max_ms) {
      if (value < c.transitiond_breaker_open_base_ms || value > range.maximum) {
        return fail(ErrorKind::kInvalid,
                    "transitiond_breaker_open_max_ms must be open_base_ms..3600000");
      }
    } else if (range.member == &Config::holdoff_max_ms) {
      if (value < c.holdoff_base_ms || value > range.maximum) {
        return fail(ErrorKind::kInvalid, "holdoff_max_ms must be holdoff_base_ms..86400000");
      }
    } else if (range.member == &Config::close_grace_ms) {
      if (value < 1000) {
        return fail(ErrorKind::kInvalid, "close_grace_ms must be >= 1000");
      }
    } else if (value < range.minimum || value > range.maximum) {
      return fail(ErrorKind::kInvalid,
                  std::format("{} must be {}..{}", range.name, range.minimum, range.maximum));
    }
  }
  if (auto valid = validate_policy(c.policy); !valid) {
    return fail(ErrorKind::kInvalid,
                "policy validation failed: invalid tiering policy: " + valid.error().message);
  }
  return {};
}

std::unexpected<Error> decode_error(const nlohmann::json& document, const Error& error) {
  const auto& msg = error.message;
  const std::string prefix = "strict JSON decode failed: json: ";
  if (msg.starts_with("unknown field ")) {
    auto name = msg.substr(msg.find('"') + 1, msg.rfind('"') - msg.find('"') - 1);
    // Only remove the schema path. Dots may be part of the unknown key itself.
    if (!document.contains(name) && name.starts_with("policy.")) {
      name.erase(0, 7);
      if (!document.at("policy").contains(name) && name.starts_with("tiers[")) {
        name.erase(0, name.find("].") + 2);
      }
    }
    return fail(ErrorKind::kInvalid,
                prefix + "unknown field " + go_json_dump(name, false, false).value());
  }
  if (msg.ends_with("has a wrong type")) {
    const auto key = msg.substr(msg.find('"') + 1, msg.rfind('"') - msg.find('"') - 1);
    std::string field = "Config." + key;
    std::string type = "string";
    const auto* value = &document;
    if (document.contains(key)) {
      value = &document.at(key);
      if (key == "policy") {
        type = "policy.Policy";
      }
      for (const auto& range : config_detail::kRanges) {
        if (range.name == key) {
          type = "int";
        }
      }
    } else if (key.starts_with("policy.tiers[")) {
      const auto index = std::stoul(key.substr(key.find('[') + 1));
      const auto member = key.substr(key.rfind('.') + 1);
      value = &document.at("policy").at("tiers").at(index).at(member);
      field = "Tier.policy.tiers." + member;
      if (member == "min_score") {
        type = "float64";
      }
      if (member == "also_matches") {
        type = "[]string";
      }
    } else if (key.starts_with("policy.")) {
      value = &document.at("policy").at(key.substr(7));
      field = "Policy." + key;
      type = key == "policy.tiers"        ? "[]policy.Tier"
             : key == "policy.ewma_alpha" ? "float64"
                                          : "int64";
    }
    if (value->is_array() && type.starts_with("[]")) {
      for (const auto& element : *value) {
        if (type == "[]string" ? !element.is_string() : !element.is_object()) {
          value = &element;
          type.erase(0, 2);
          break;
        }
      }
    }
    std::string actual = value->is_boolean() ? "bool" : value->type_name();
    if (value->is_number() && type.starts_with("int")) {
      actual += " " + value->dump();
    }
    return fail(ErrorKind::kInvalid,
                prefix + std::format("cannot unmarshal {} into Go struct field {} of type {}",
                                     actual, field, type));
  }
  return std::unexpected(error);
}

Result<Config> load(const std::filesystem::path& path, bool mode) {
  const auto input = read_file(path);
  if (!input) {
    const auto& e = input.error();
    std::string reason = std::generic_category().message(e.code);
    reason.front() = static_cast<char>(std::tolower(static_cast<unsigned char>(reason.front())));
    if (e.code == EISDIR || e.message.ends_with("read failed")) {
      return fail(ErrorKind::kInvalid,
                  std::format("failed to read config: read {}: {}", path.string(), reason));
    }
    return fail(ErrorKind::kInvalid, std::format("cannot open config file {}: open {}: {}",
                                                 go_json_dump(path.string(), false, false).value(),
                                                 path.string(), reason));
  }
  const auto text = trim_space(*input);
  const auto document = parse_strict_json(*input);
  if (!document) {
    // Reword strict JSON parser failures to match the reference CLI error messages.
    const auto& msg = document.error().message;
    if (text.empty()) {
      return fail(ErrorKind::kInvalid, "invalid JSON: EOF");
    }
    if (msg == "the document must be a JSON object" || msg == "null is not allowed" ||
        (!text.starts_with('{') && msg.contains("; expected end of input"))) {
      return fail(ErrorKind::kInvalid, "top-level JSON must be an object");
    }
    if (msg.starts_with("null is not allowed in field ")) {
      return fail(ErrorKind::kInvalid,
                  "null value not allowed at " +
                      msg.substr(msg.find('"') + 1, msg.rfind('"') - msg.find('"') - 1));
    }
    if (msg.starts_with("invalid JSON:")) {
      if (msg.contains("; expected end of input")) {
        return fail(ErrorKind::kInvalid, "trailing data after JSON");
      }
      if (msg.contains("unexpected end of input")) {
        return fail(ErrorKind::kInvalid, "invalid JSON: unexpected EOF");
      }
      if (!std::string_view("{[ntf-0123456789\"").contains(text.front())) {
        return fail(
            ErrorKind::kInvalid,
            std::format("invalid JSON: invalid character '{}' looking for beginning of value",
                        text.front()));
      }
    }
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
  fields.optional("policy", policy);
  if (auto result = fields.finish(); !result) {
    return decode_error(*document, result.error());
  }

  auto parsed = parse_policy(policy);
  if (!parsed) {
    return decode_error(*document, parsed.error());
  }
  c.policy = std::move(*parsed);

  if (c.ceph_cluster.empty()) {
    return fail(ErrorKind::kInvalid, "ceph_cluster must not be empty");
  }
  if (c.base_namespace.empty()) {
    return fail(ErrorKind::kInvalid, "base_namespace must not be empty");
  }
  if (!mode && !document->contains("policy")) {
    return fail(ErrorKind::kInvalid, "missing required field 'policy'");
  }
  if (auto valid = validate(c, mode); !valid) {
    return std::unexpected(valid.error());
  }
  return c;
}

}  // namespace

Result<Config> load_config(const std::filesystem::path& path) { return load(path, false); }

Result<Config> load_mode_config(const std::filesystem::path& path) { return load(path, true); }

Result<void> validate_day_seconds(const Config& c, std::int64_t day_seconds) {
  if (day_seconds < kMinDaySeconds || day_seconds > kMaxDaySeconds) {
    return fail(ErrorKind::kInvalid, std::format("invalid day_seconds: {}", day_seconds));
  }
  const auto day_ms = day_seconds * 1000;
  if (c.close_grace_ms < 1000) {
    return fail(ErrorKind::kInvalid,
                std::format("close_grace_ms ({}) must be >= 1000", c.close_grace_ms));
  }
  if (c.close_grace_ms >= day_ms) {
    return fail(ErrorKind::kInvalid, std::format("close_grace_ms ({}) must be < ds*1000 ({})",
                                                 c.close_grace_ms, day_ms));
  }
  if (c.scheduler_tick_ms > day_ms) {
    return fail(ErrorKind::kInvalid, std::format("scheduler_tick_ms ({}) must be <= ds*1000 ({})",
                                                 c.scheduler_tick_ms, day_ms));
  }
  return check_lease(c);
}

Result<std::vector<std::uint32_t>> parse_ingress_ids(const std::filesystem::path& path) {
  auto io_error = [&](std::string_view operation, int code) {
    std::string reason = std::generic_category().message(code);
    reason.front() = static_cast<char>(std::tolower(static_cast<unsigned char>(reason.front())));
    return fail(ErrorKind::kInvalid, std::format("{} {}: {}", operation, path.string(), reason));
  };
  std::ifstream input(path);
  if (!input) {
    return io_error("cannot open ingress IDs file: open", errno);
  }
  std::vector<std::uint32_t> ids;
  std::unordered_set<std::uint32_t> seen;
  // Match the 64 KiB line limit of the reference scanner, which reserves one byte for a delimiter
  // even on the final unterminated line.
  std::array<char, 65536> buffer{};
  std::size_t number = 0;
  while (input.getline(buffer.data(), buffer.size())) {
    ++number;
    const auto length = static_cast<std::size_t>(input.gcount() - (input.eof() ? 0 : 1));
    const auto line = trim_space({buffer.data(), length});
    if (line.empty() || line.starts_with('#')) {
      continue;
    }
    const auto parsed = parse_canonical_uint64(line, 1, std::numeric_limits<std::uint32_t>::max());
    if (!parsed) {
      auto quoted = go_json_dump(line, false, false).value();
      std::string detail = parsed.error().message + " " + quoted;
      if (parsed.error().message == "numeric value out of bounds") {
        detail = std::format("value {} out of bounds [1, 4294967295]", line);
      }
      if (parsed.error().message == "numeric overflow") {
        detail =
            std::format("numeric parse error {}: strconv.ParseUint: parsing {}: value out of range",
                        quoted, quoted);
      }
      return fail(
          ErrorKind::kInvalid,
          std::format(
              "line {} invalid canonical ID {}: permanent store error (EACCES/EPERM/EINVAL/E2BIG): "
              "bucket control object is corrupt or missing required keys: {}",
              number, quoted, detail));
    }
    const auto id = static_cast<std::uint32_t>(*parsed);
    if (!seen.insert(id).second) {
      return fail(ErrorKind::kInvalid,
                  std::format("duplicate ingress ID {} at line {}", id, number));
    }
    ids.push_back(id);
  }
  if (input.bad()) {
    return io_error("scanner error: read", errno);
  }
  if (!input.eof()) {
    return fail(ErrorKind::kInvalid, "scanner error: bufio.Scanner: token too long");
  }
  if (ids.empty()) {
    return fail(ErrorKind::kInvalid,
                std::format("ingress IDs file {} has no valid IDs",
                            go_json_dump(path.string(), false, false).value()));
  }
  return ids;
}
}  // namespace tiering::agent
