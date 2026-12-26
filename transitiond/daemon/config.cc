// SPDX-License-Identifier: LGPL-2.1-or-later

#include "config.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>

#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "config_json.h"
#include "file_descriptor.h"
#include "index_lookup.h"

namespace rgw::tier::transition {

namespace {

constexpr size_t kMaxConfigFileSize = 65536;

bool is_printable_ascii(std::string_view s) noexcept {
  for (const char c : s) {
    const auto uc = static_cast<unsigned char>(c);
    if (uc < 0x21 || uc > 0x7E) {
      return false;
    }
  }
  return true;
}

bool validate_debug_rgw(std::string_view s) noexcept {
  if (s.empty()) {
    return false;
  }
  size_t slash = s.find('/');
  auto parse_part = [](std::string_view p) -> int {
    if (p.empty() || p.size() > 2) {
      return -1;
    }
    for (char c : p) {
      if (!std::isdigit(static_cast<unsigned char>(c))) {
        return -1;
      }
    }
    if (p.size() == 2 && p[0] == '0') {
      return -1;  // no leading zero
    }
    int val = std::stoi(std::string(p));
    if (val < 0 || val > 20) {
      return -1;
    }
    return val;
  };

  if (slash == std::string_view::npos) {
    return parse_part(s) >= 0;
  }
  int p1 = parse_part(s.substr(0, slash));
  int p2 = parse_part(s.substr(slash + 1));
  return (p1 >= 0 && p2 >= 0);
}

}  // namespace

mode_t Config::parsed_socket_mode() const noexcept {
  return static_cast<mode_t>(std::strtoul(socket_mode.c_str(), nullptr, 8));
}

int parse_and_validate_config(std::string_view json_str, Config* out_cfg, std::string* err_msg) {
  StrictJsonParser parser(json_str);
  std::unordered_map<std::string, JsonVal> fields;
  std::string parse_err;
  if (!parser.parse(fields, parse_err)) {
    if (err_msg) {
      *err_msg = "config json parse error: " + parse_err;
    }
    return -EINVAL;
  }

  static const std::set<std::string> k_allowed_keys = {
      "socket_path",
      "socket_mode",
      "lock_path",
      "worker_threads",
      "accept_queue_capacity",
      "request_read_timeout_ms",
      "response_write_timeout_ms",
      "shutdown_grace_ms",
      "metrics_interval_ms",
      "allowed_placement_ids",
      "allowed_storage_classes",
      "ceph_cluster",
      "ceph_conf",
      "ceph_identity",
      "keyring_path",
      "admin_socket_path",
      "debug_rgw",
      "rgw_realm",
      "rgw_zonegroup",
      "rgw_zone",
      "rados_osd_op_timeout_seconds",
      "rados_mon_op_timeout_seconds",
      "index_lookup",
      "log_discover",
  };

  for (const auto& [k, v] : fields) {
    if (k_allowed_keys.find(k) == k_allowed_keys.end()) {
      if (err_msg) {
        *err_msg = "unknown configuration key: " + k;
      }
      return -EINVAL;
    }
  }

  for (const auto& k : k_allowed_keys) {
    if (k == "index_lookup" || k == "log_discover") {
      continue;
    }
    if (fields.find(k) == fields.end()) {
      if (err_msg) {
        *err_msg = "missing required configuration key: " + k;
      }
      return -EINVAL;
    }
  }

  Config cfg;

  auto get_str = [&](const std::string& key, std::string& out) -> bool {
    const auto& v = fields[key];
    if (v.type != JsonType::String) {
      if (err_msg) {
        *err_msg = "key '" + key + "' must be a string";
      }
      return false;
    }
    out = std::get<std::string>(v.data);
    return true;
  };

  auto get_uint = [&](const std::string& key, uint32_t& out) -> bool {
    const auto& v = fields[key];
    if (v.type != JsonType::Number) {
      if (err_msg) {
        *err_msg = "key '" + key + "' must be an unsigned integer";
      }
      return false;
    }
    uint64_t n = std::get<uint64_t>(v.data);
    if (n > UINT32_MAX) {
      if (err_msg) {
        *err_msg = "key '" + key + "' exceeds 32-bit unsigned range";
      }
      return false;
    }
    out = static_cast<uint32_t>(n);
    return true;
  };

  auto get_str_array = [&](const std::string& key, std::vector<std::string>& out) -> bool {
    const auto& v = fields[key];
    if (v.type != JsonType::StringArray) {
      if (err_msg) {
        *err_msg = "key '" + key + "' must be an array of strings";
      }
      return false;
    }
    out = std::get<std::vector<std::string>>(v.data);
    return true;
  };

  auto get_bool = [&](const std::string& key, bool& out) -> bool {
    const auto& v = fields[key];
    if (v.type != JsonType::Boolean) {
      if (err_msg) {
        *err_msg = "key '" + key + "' must be a boolean";
      }
      return false;
    }
    out = std::get<bool>(v.data);
    return true;
  };

  if (!get_str("socket_path", cfg.socket_path) || !get_str("socket_mode", cfg.socket_mode) ||
      !get_str("lock_path", cfg.lock_path) || !get_uint("worker_threads", cfg.worker_threads) ||
      !get_uint("accept_queue_capacity", cfg.accept_queue_capacity) ||
      !get_uint("request_read_timeout_ms", cfg.request_read_timeout_ms) ||
      !get_uint("response_write_timeout_ms", cfg.response_write_timeout_ms) ||
      !get_uint("shutdown_grace_ms", cfg.shutdown_grace_ms) ||
      !get_uint("metrics_interval_ms", cfg.metrics_interval_ms) ||
      !get_str_array("allowed_placement_ids", cfg.allowed_placement_ids) ||
      !get_str_array("allowed_storage_classes", cfg.allowed_storage_classes) ||
      !get_str("ceph_cluster", cfg.ceph_cluster) || !get_str("ceph_conf", cfg.ceph_conf) ||
      !get_str("ceph_identity", cfg.ceph_identity) || !get_str("keyring_path", cfg.keyring_path) ||
      !get_str("admin_socket_path", cfg.admin_socket_path) ||
      !get_str("debug_rgw", cfg.debug_rgw) || !get_str("rgw_realm", cfg.rgw_realm) ||
      !get_str("rgw_zonegroup", cfg.rgw_zonegroup) || !get_str("rgw_zone", cfg.rgw_zone) ||
      !get_uint("rados_osd_op_timeout_seconds", cfg.rados_osd_op_timeout_seconds) ||
      !get_uint("rados_mon_op_timeout_seconds", cfg.rados_mon_op_timeout_seconds)) {
    return -EINVAL;
  }

  if (fields.find("index_lookup") != fields.end()) {
    std::string val;
    if (!get_str("index_lookup", val)) {
      return -EINVAL;
    }
    if (val == "point") {
      cfg.index_lookup = IndexLookupMode::Point;
    } else if (val == "list") {
      cfg.index_lookup = IndexLookupMode::List;
    } else {
      if (err_msg) {
        *err_msg = "invalid index_lookup: must be \"point\" or \"list\"";
      }
      return -EINVAL;
    }
  } else {
    cfg.index_lookup = IndexLookupMode::Point;
  }

  if (fields.find("log_discover") != fields.end()) {
    if (!get_bool("log_discover", cfg.log_discover)) {
      return -EINVAL;
    }
  } else {
    cfg.log_discover = false;
  }

  // socket_path: absolute, <= 107 bytes, no NUL
  if (cfg.socket_path.empty() || cfg.socket_path[0] != '/' ||
      cfg.socket_path.size() > sizeof(sockaddr_un::sun_path) - 1 ||
      cfg.socket_path.find('\0') != std::string::npos) {
    if (err_msg) {
      *err_msg = "invalid socket_path: must be absolute and <= 107 bytes without NUL";
    }
    return -EINVAL;
  }

  // socket_mode: exactly 4 octal digits, starts with 0, not world-writable
  if (cfg.socket_mode.size() != 4 || cfg.socket_mode[0] != '0') {
    if (err_msg) {
      *err_msg = "invalid socket_mode: must be 4 octal digits starting with 0";
    }
    return -EINVAL;
  }
  for (char c : cfg.socket_mode) {
    if (c < '0' || c > '7') {
      if (err_msg) {
        *err_msg = "invalid socket_mode: non-octal digit";
      }
      return -EINVAL;
    }
  }
  const mode_t mode_val = cfg.parsed_socket_mode();
  if ((mode_val & 0002) != 0) {
    if (err_msg) {
      *err_msg = "invalid socket_mode: world-writable socket forbidden";
    }
    return -EINVAL;
  }

  // lock_path: absolute
  if (cfg.lock_path.empty() || cfg.lock_path[0] != '/') {
    if (err_msg) {
      *err_msg = "invalid lock_path: must be an absolute path";
    }
    return -EINVAL;
  }

  // worker_threads: 1..256
  if (cfg.worker_threads < 1 || cfg.worker_threads > 256) {
    if (err_msg) {
      *err_msg = "invalid worker_threads: must be between 1 and 256";
    }
    return -EINVAL;
  }

  // accept_queue_capacity: 1..4096
  if (cfg.accept_queue_capacity < 1 || cfg.accept_queue_capacity > 4096) {
    if (err_msg) {
      *err_msg = "invalid accept_queue_capacity: must be between 1 and 4096";
    }
    return -EINVAL;
  }

  // request_read_timeout_ms: 100..600000
  if (cfg.request_read_timeout_ms < 100 || cfg.request_read_timeout_ms > 600000) {
    if (err_msg) {
      *err_msg = "invalid request_read_timeout_ms: must be between 100 and 600000";
    }
    return -EINVAL;
  }

  // response_write_timeout_ms: 100..600000
  if (cfg.response_write_timeout_ms < 100 || cfg.response_write_timeout_ms > 600000) {
    if (err_msg) {
      *err_msg = "invalid response_write_timeout_ms: must be between 100 and 600000";
    }
    return -EINVAL;
  }

  // shutdown_grace_ms: 1000..3600000
  if (cfg.shutdown_grace_ms < 1000 || cfg.shutdown_grace_ms > 3600000) {
    if (err_msg) {
      *err_msg = "invalid shutdown_grace_ms: must be between 1000 and 3600000";
    }
    return -EINVAL;
  }

  // metrics_interval_ms: 1000..3600000
  if (cfg.metrics_interval_ms < 1000 || cfg.metrics_interval_ms > 3600000) {
    if (err_msg) {
      *err_msg = "invalid metrics_interval_ms: must be between 1000 and 3600000";
    }
    return -EINVAL;
  }

  // allowed_placement_ids: non-empty, 1..128 printable ASCII, no duplicates
  if (cfg.allowed_placement_ids.empty()) {
    if (err_msg) {
      *err_msg = "allowed_placement_ids must not be empty";
    }
    return -EINVAL;
  }
  std::set<std::string> seen_placements;
  for (const auto& pid : cfg.allowed_placement_ids) {
    if (pid.empty() || pid.size() > 128 || !is_printable_ascii(pid)) {
      if (err_msg) {
        *err_msg = "invalid element in allowed_placement_ids: " + pid;
      }
      return -EINVAL;
    }
    if (seen_placements.find(pid) != seen_placements.end()) {
      if (err_msg) {
        *err_msg = "duplicate element in allowed_placement_ids: " + pid;
      }
      return -EINVAL;
    }
    seen_placements.insert(pid);
  }

  // allowed_storage_classes: non-empty, 1..128 printable ASCII, no duplicates
  if (cfg.allowed_storage_classes.empty()) {
    if (err_msg) {
      *err_msg = "allowed_storage_classes must not be empty";
    }
    return -EINVAL;
  }
  std::set<std::string> seen_classes;
  for (const auto& sc : cfg.allowed_storage_classes) {
    if (sc.empty() || sc.size() > 128 || !is_printable_ascii(sc)) {
      if (err_msg) {
        *err_msg = "invalid element in allowed_storage_classes: " + sc;
      }
      return -EINVAL;
    }
    if (seen_classes.find(sc) != seen_classes.end()) {
      if (err_msg) {
        *err_msg = "duplicate element in allowed_storage_classes: " + sc;
      }
      return -EINVAL;
    }
    seen_classes.insert(sc);
  }

  // ceph_cluster: non-empty
  if (cfg.ceph_cluster.empty()) {
    if (err_msg) {
      *err_msg = "ceph_cluster must not be empty";
    }
    return -EINVAL;
  }

  // ceph_conf: absolute
  if (cfg.ceph_conf.empty() || cfg.ceph_conf[0] != '/') {
    if (err_msg) {
      *err_msg = "ceph_conf must be an absolute path";
    }
    return -EINVAL;
  }

  // ceph_identity: starts with "client.", rejects "CHANGE-ME"
  if (cfg.ceph_identity.rfind("client.", 0) != 0) {
    if (err_msg) {
      *err_msg = "ceph_identity must start with 'client.'";
    }
    return -EINVAL;
  }
  if (cfg.ceph_identity.find("CHANGE-ME") != std::string::npos) {
    if (err_msg) {
      *err_msg = "ceph_identity contains unresolved placeholder 'CHANGE-ME'";
    }
    return -EINVAL;
  }

  // keyring_path: absolute, rejects "CHANGE-ME"
  if (cfg.keyring_path.empty() || cfg.keyring_path[0] != '/') {
    if (err_msg) {
      *err_msg = "keyring_path must be an absolute path";
    }
    return -EINVAL;
  }
  if (cfg.keyring_path.find("CHANGE-ME") != std::string::npos) {
    if (err_msg) {
      *err_msg = "keyring_path contains unresolved placeholder 'CHANGE-ME'";
    }
    return -EINVAL;
  }

  // admin_socket_path: empty (disabled) OR absolute <= 107 bytes
  if (!cfg.admin_socket_path.empty()) {
    if (cfg.admin_socket_path[0] != '/' ||
        cfg.admin_socket_path.size() > sizeof(sockaddr_un::sun_path) - 1 ||
        cfg.admin_socket_path.find('\0') != std::string::npos) {
      if (err_msg) {
        *err_msg = "invalid admin_socket_path: must be empty or absolute <= 107 bytes without NUL";
      }
      return -EINVAL;
    }
  }

  // debug_rgw: N or N/M where N, M in 0..20
  if (!validate_debug_rgw(cfg.debug_rgw)) {
    if (err_msg) {
      *err_msg = "invalid debug_rgw: must be N or N/M (0..20)";
    }
    return -EINVAL;
  }

  // rgw_realm, rgw_zonegroup, rgw_zone: no NUL
  if (cfg.rgw_realm.find('\0') != std::string::npos ||
      cfg.rgw_zonegroup.find('\0') != std::string::npos ||
      cfg.rgw_zone.find('\0') != std::string::npos) {
    if (err_msg) {
      *err_msg = "rgw_realm, rgw_zonegroup, or rgw_zone contains embedded NUL";
    }
    return -EINVAL;
  }

  // rados_osd_op_timeout_seconds: 0..3600
  if (cfg.rados_osd_op_timeout_seconds > 3600) {
    if (err_msg) {
      *err_msg = "rados_osd_op_timeout_seconds must be between 0 and 3600";
    }
    return -EINVAL;
  }

  // rados_mon_op_timeout_seconds: 0..3600
  if (cfg.rados_mon_op_timeout_seconds > 3600) {
    if (err_msg) {
      *err_msg = "rados_mon_op_timeout_seconds must be between 0 and 3600";
    }
    return -EINVAL;
  }

  if (out_cfg) {
    *out_cfg = std::move(cfg);
  }
  return 0;
}

int load_config_from_file(const std::string& path, Config* out_cfg, std::string* err_msg) {
  int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    if (err_msg) {
      *err_msg = "failed to open config file: " + std::string(strerror(errno));
    }
    return -errno;
  }

  FileDescriptor file(fd);
  struct stat st;
  if (fstat(fd, &st) < 0) {
    int err = errno;
    if (err_msg) {
      *err_msg = "failed to fstat config file: " + std::string(strerror(err));
    }
    return -err;
  }

  if (!S_ISREG(st.st_mode)) {
    if (err_msg) {
      *err_msg = "config file is not a regular file";
    }
    return -EINVAL;
  }

  if (static_cast<size_t>(st.st_size) > kMaxConfigFileSize) {
    if (err_msg) {
      *err_msg = "config file exceeds 64 KiB maximum allowed size";
    }
    return -EFBIG;
  }

  std::string content;
  content.resize(static_cast<size_t>(st.st_size));
  size_t bytes_read = 0;
  while (bytes_read < content.size()) {
    ssize_t n = read(fd, content.data() + bytes_read, content.size() - bytes_read);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      int err = errno;
      if (err_msg) {
        *err_msg = "failed to read config file: " + std::string(strerror(err));
      }
      return -err;
    }
    if (n == 0) {
      break;
    }
    bytes_read += static_cast<size_t>(n);
  }

  content.resize(bytes_read);
  return parse_and_validate_config(content, out_cfg, err_msg);
}

}  // namespace rgw::tier::transition
