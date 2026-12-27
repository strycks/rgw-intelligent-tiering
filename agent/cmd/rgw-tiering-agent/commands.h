// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include "tiering/agent/config.h"
#include "tiering/agent/lifecycle.h"
#include "tiering/agent/worker.h"
#include "tiering/clock.h"
#include "tiering/error.h"
#include "tiering/identity.h"
#include "tiering/rados_cluster.h"
#include "tiering/store.h"

namespace tiering::agent::cli {
enum class Command { Run, Once, Eval, Inspect, Reconcile, Get, Set };

struct Options {
  Command command;
  ObjectId object{};
  std::optional<std::int64_t> day{};
  bool include_open = false;
  bool dry = false;
  WorkerHooks hooks{};
};

struct Context {
  const Options& options;
  const Config& config;
  RadosCluster& cluster;
  std::int64_t ds;
  const std::vector<std::uint32_t>& ids;
  Clock& clock;
  std::function<std::stop_token()> enable_stop;
  Result<std::unique_ptr<ScheduleStore>> schedule_store() const;
  Result<WorkerResources> stores() const;
};

int failure(std::string_view step, std::string_view message, int code = 1);
int mode_error(const Error& error);
int mode(ModeStore& store, const Config& config, std::optional<std::int64_t> day_seconds);
int inspect(const Context& ctx, WorkerResources& stores);
int reconcile(const Context& ctx, WorkerResources& stores);
int evaluate(const Context& ctx, WorkerResources stores);
int run_once(const Context& ctx, const LifecycleDeps& deps);
int execute(const Context& ctx);
int start(const Options& options, const std::string& path);
}  // namespace tiering::agent::cli
