// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/agent/fault_hooks.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <expected>
#include <format>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "fault_hooks_impl.h"
#include "tiering/agent/worker.h"
#include "tiering/error.h"

namespace tiering::agent {
namespace {

constexpr const char* kHookEnvVar = "RGW_TIERING_AGENT_TEST_HOOK";
constexpr const char* kKeyFilterEnvVar = "RGW_TIERING_AGENT_TEST_HOOK_KEY_HEX";

class ScopedFd {
 public:
  explicit ScopedFd(int fd) noexcept : fd_(fd) {}

  ScopedFd(const ScopedFd&) = delete;
  ScopedFd& operator=(const ScopedFd&) = delete;
  ScopedFd(ScopedFd&&) = delete;
  ScopedFd& operator=(ScopedFd&&) = delete;

  ~ScopedFd() {
    if (fd_ >= 0) {
      ::close(fd_);
    }
  }

  int get() const noexcept { return fd_; }

 private:
  int fd_ = -1;
};

bool is_ascii_space(char c) noexcept {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
}

std::string_view trim_ascii(std::string_view s) noexcept {
  while (!s.empty() && is_ascii_space(s.front())) {
    s.remove_prefix(1);
  }
  while (!s.empty() && is_ascii_space(s.back())) {
    s.remove_suffix(1);
  }
  return s;
}

std::vector<std::string_view> split_char(std::string_view s, char sep) {
  std::vector<std::string_view> parts;
  std::size_t start = 0;
  for (;;) {
    const auto pos = s.find(sep, start);
    if (pos == std::string_view::npos) {
      parts.push_back(s.substr(start));
      break;
    }
    parts.push_back(s.substr(start, pos - start));
    start = pos + 1;
  }
  return parts;
}

int hex_nibble(char c) noexcept {
  if (c >= '0' && c <= '9') {
    return c - '0';
  }
  if (c >= 'a' && c <= 'f') {
    return 10 + (c - 'a');
  }
  if (c >= 'A' && c <= 'F') {
    return 10 + (c - 'A');
  }
  return -1;
}

void default_write_file(const std::string& path, std::string_view data) {
  const int raw_fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
  if (raw_fd < 0) {
    return;
  }
  const ScopedFd fd(raw_fd);
  std::size_t offset = 0;
  while (offset < data.size()) {
    const ssize_t n = ::write(fd.get(), data.data() + offset, data.size() - offset);
    if (n > 0) {
      offset += static_cast<std::size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR) {
      continue;
    }
    return;
  }
}

bool default_file_exists(const std::string& path) {
  struct stat st{};
  return ::stat(path.c_str(), &st) == 0 || errno != ENOENT;
}

FaultHookOps fill_default_ops(FaultHookOps ops) {
  if (!ops.exit) {
    ops.exit = [](int code) { std::_Exit(code); };
  }
  if (!ops.write_file) {
    ops.write_file = default_write_file;
  }
  if (!ops.file_exists) {
    ops.file_exists = default_file_exists;
  }
  if (!ops.sleep) {
    ops.sleep = [](std::chrono::milliseconds d) { std::this_thread::sleep_for(d); };
  }
  if (!ops.now) {
    ops.now = []() { return std::chrono::steady_clock::now(); };
  }
  return ops;
}

std::string_view read_env(const char* name) {
  const char* value = std::getenv(name);
  return value != nullptr ? std::string_view(value) : std::string_view{};
}

}  // namespace

Result<std::optional<std::string>> parse_key_filter_hex(std::string_view hex) {
  if (hex.empty()) {
    return std::nullopt;
  }
  if (hex.size() % 2 != 0) {
    return fail(ErrorKind::kInvalid,
                std::format("invalid test hook specification: key filter hex must have even "
                            "length, got \"{}\"",
                            hex),
                EINVAL);
  }
  std::string raw;
  raw.reserve(hex.size() / 2);
  for (std::size_t i = 0; i < hex.size(); i += 2) {
    const int hi = hex_nibble(hex[i]);
    const int lo = hex_nibble(hex[i + 1]);
    if (hi < 0 || lo < 0) {
      return fail(
          ErrorKind::kInvalid,
          std::format("invalid test hook specification: invalid key filter hex \"{}\"", hex),
          EINVAL);
    }
    raw.push_back(static_cast<char>(static_cast<std::uint8_t>((hi << 4) | lo)));
  }
  return raw;
}

Result<std::optional<ParsedHook>> parse_hook_spec(std::string_view spec) {
  spec = trim_ascii(spec);
  if (spec.empty()) {
    return std::nullopt;
  }
  const auto parts = split_char(spec, ':');
  if (parts.size() < 2) {
    return fail(ErrorKind::kInvalid,
                std::format("invalid test hook specification: expected at least "
                            "<point>:<action>, got \"{}\"",
                            spec),
                EINVAL);
  }

  ParsedHook parsed;
  if (parts[0] == "after_cas_commit") {
    parsed.point = HookPoint::kAfterCasCommit;
  } else if (parts[0] == "after_cas1") {
    parsed.point = HookPoint::kAfterCas1;
  } else if (parts[0] == "gc_after_counters") {
    parsed.point = HookPoint::kGcAfterCounters;
  } else {
    return fail(ErrorKind::kInvalid,
                std::format("invalid test hook specification: unknown hook point \"{}\"", parts[0]),
                EINVAL);
  }

  if (parts[1] == "exit") {
    if (parts.size() != 2) {
      return fail(ErrorKind::kInvalid,
                  std::format("invalid test hook specification: action 'exit' does not take "
                              "arguments: \"{}\"",
                              spec),
                  EINVAL);
    }
    parsed.action = HookAction::kExit;
  } else if (parts[1] == "pause") {
    if (parts.size() != 3 || trim_ascii(parts[2]).empty()) {
      return fail(ErrorKind::kInvalid,
                  std::format("invalid test hook specification: action 'pause' requires "
                              "non-empty path: \"{}\"",
                              spec),
                  EINVAL);
    }
    parsed.action = HookAction::kPause;
    parsed.arg = std::string(parts[2]);
  } else {
    return fail(ErrorKind::kInvalid,
                std::format("invalid test hook specification: unknown action \"{}\"", parts[1]),
                EINVAL);
  }

  return parsed;
}

FaultHooks::FaultHooks(ParsedHook parsed, std::optional<std::string> key_filter, FaultHookOps ops)
    : parsed_(std::move(parsed)),
      key_filter_(std::move(key_filter)),
      ops_(fill_default_ops(std::move(ops))) {}

Result<std::shared_ptr<FaultHooks>> FaultHooks::create(std::string_view spec,
                                                       std::string_view key_hex, FaultHookOps ops) {
  auto key_filter = parse_key_filter_hex(key_hex);
  if (!key_filter) {
    return std::unexpected(key_filter.error());
  }
  auto parsed = parse_hook_spec(spec);
  if (!parsed) {
    return std::unexpected(parsed.error());
  }
  auto opt_filter = std::move(*key_filter);
  auto opt_parsed = std::move(*parsed);
  if (!opt_parsed.has_value()) {
    if (opt_filter.has_value()) {
      return fail(ErrorKind::kInvalid,
                  std::format("invalid test hook specification: {} specified without {}",
                              kKeyFilterEnvVar, kHookEnvVar),
                  EINVAL);
    }
    return std::shared_ptr<FaultHooks>{};
  }
  auto parsed_hook = std::move(*opt_parsed);
  if (opt_filter.has_value() && parsed_hook.point != HookPoint::kGcAfterCounters) {
    return fail(
        ErrorKind::kInvalid,
        std::format("invalid test hook specification: {} is only supported for gc_after_counters",
                    kKeyFilterEnvVar),
        EINVAL);
  }
  return std::shared_ptr<FaultHooks>(
      new FaultHooks(std::move(parsed_hook), std::move(opt_filter), std::move(ops)));
}

void FaultHooks::trigger_key(HookPoint point, std::string_view key) {
  if (key_filter_ && key != *key_filter_) {
    return;
  }
  trigger(point);
}

void FaultHooks::trigger(HookPoint point) {
  if (point != parsed_.point) {
    return;
  }
  bool expected = false;
  if (!triggered_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
    return;
  }
  execute();
}

void FaultHooks::execute() {
  if (parsed_.action == HookAction::kExit) {
    ops_.exit(kFaultHookExitCode);
    return;
  }
  ops_.write_file(parsed_.arg + ".reached", "reached\n");
  const auto start = ops_.now();
  for (;;) {
    if (!ops_.file_exists(parsed_.arg)) {
      return;
    }
    if (ops_.now() - start > kFaultHookPauseTimeout) {
      ops_.exit(kFaultHookPauseTimeoutExitCode);
      return;
    }
    ops_.sleep(kFaultHookPausePollInterval);
  }
}

Result<std::shared_ptr<FaultHooks>> init_fault_hooks_from_env() {
  return FaultHooks::create(read_env(kHookEnvVar), read_env(kKeyFilterEnvVar));
}

bool fault_hooks_compiled() noexcept { return true; }

WorkerHooks fault_worker_hooks(const std::shared_ptr<FaultHooks>& hooks) {
  if (!hooks) {
    return {};
  }
  WorkerHooks wh;
  wh.after_claim = [hooks]() { hooks->trigger(HookPoint::kAfterCas1); };
  wh.after_commit = [hooks]() { hooks->trigger(HookPoint::kAfterCasCommit); };
  wh.after_counters = [hooks](const std::string& key) {
    hooks->trigger_key(HookPoint::kGcAfterCounters, key);
  };
  return wh;
}

}  // namespace tiering::agent
