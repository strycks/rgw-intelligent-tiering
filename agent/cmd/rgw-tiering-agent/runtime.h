// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once
#include <iostream>

#include "commands.h"
#include "tiering/agent/assembly.h"
#include "tiering/agent/control_cache.h"
#include "tiering/agent/dispatch.h"
#include "tiering/agent/job.h"
#include "tiering/agent/metrics.h"
#include "tiering/agent/pending_cache.h"
#include "tiering/agent/worker.h"
#include "tiering/socket_transition_client.h"

namespace tiering::agent::cli {
struct Runtime {
  const Context& ctx;
  Logger logger{std::cout};
  Metrics metrics{};
  InflightSet inflight{};
  ControlCache controls{};
  PendingCache pending{};
  SocketTransitionClient client{ctx.config.transition_socket, ctx.clock,
                                ctx.config.transition_dial_timeout()};
  DispatchGuard guard = ctx.options.command == Command::Run
                            ? build_dispatch_guard(ctx.config, ctx.clock, metrics)
                            : DispatchGuard{};
  // Workers take references even when dispatch backoff is disabled.
  Breaker disabled_breaker{0, {}, ctx.clock, metrics};
  Holdoff disabled_holdoff{0, {}, ctx.clock, metrics};
  WorkerShared shared{
      ctx.config,
      ctx.ds,
      ctx.ids,
      ctx.clock,
      client,
      metrics,
      inflight,
      controls,
      pending,
      guard.breaker ? *guard.breaker : disabled_breaker,
      guard.holdoff ? *guard.holdoff : disabled_holdoff,
      [this](const JobLog& job) { return logger.write(job.line(ctx.clock.now())); },
      [this](const DiagLog& diag) { return logger.write(diag.line(ctx.clock.now())); }};
};
}  // namespace tiering::agent::cli
