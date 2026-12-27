// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "tiering/agent/fault_hooks.h"
#include "tiering/agent/worker.h"
#include "tiering/clock.h"
#include "tiering/error.h"

namespace tiering::agent {

inline constexpr int kFaultHookExitCode = 86;
inline constexpr int kFaultHookPauseTimeoutExitCode = 87;
inline constexpr auto kFaultHookPauseTimeout = std::chrono::seconds(120);
inline constexpr auto kFaultHookPausePollInterval = std::chrono::milliseconds(100);

enum class HookPoint {
  kAfterCasCommit,
  kAfterCas1,
  kGcAfterCounters,
};

enum class HookAction {
  kExit,
  kPause,
};

struct ParsedHook {
  HookPoint point = HookPoint::kAfterCas1;
  HookAction action = HookAction::kExit;
  std::string arg;
};

struct FaultHookOps {
  std::function<void(int)> exit{};
  std::function<void(const std::string&, std::string_view)> write_file{};
  std::function<bool(const std::string&)> file_exists{};
  std::function<void(std::chrono::milliseconds)> sleep{};
  std::function<SteadyTime()> now{};
};

// Parses `<point>:<action>[:<arg>]`. Empty or whitespace-only input returns std::nullopt.
Result<std::optional<ParsedHook>> parse_hook_spec(std::string_view spec);

// Parses an optional even-length hex key filter with no whitespace. Empty input returns
// std::nullopt.
Result<std::optional<std::string>> parse_key_filter_hex(std::string_view hex);

// Holds one configured fault hook and ensures it triggers at most once per instance.
class FaultHooks {
 public:
  static Result<std::shared_ptr<FaultHooks>> create(std::string_view spec, std::string_view key_hex,
                                                    FaultHookOps ops = {});

  void trigger(HookPoint point);
  void trigger_key(HookPoint point, std::string_view key);

  HookPoint point() const noexcept { return parsed_.point; }

  HookAction action() const noexcept { return parsed_.action; }

  const std::string& arg() const noexcept { return parsed_.arg; }

 private:
  FaultHooks(ParsedHook parsed, std::optional<std::string> key_filter, FaultHookOps ops);
  void execute();

  ParsedHook parsed_;
  std::optional<std::string> key_filter_;
  FaultHookOps ops_;
  std::atomic<bool> triggered_{false};
};

}  // namespace tiering::agent
