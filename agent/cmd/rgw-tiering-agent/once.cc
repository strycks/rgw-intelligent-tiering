// SPDX-License-Identifier: LGPL-2.1-or-later
#include <chrono>
#include <iostream>

#include "commands.h"
#include "tiering/agent/closed_day.h"
#include "tiering/agent/lifecycle.h"
#include "tiering/agent/metrics.h"
#include "tiering/agent/scheduler.h"
#include "tiering/go_json.h"

namespace tiering::agent::cli {
int run_once(const Context& ctx, const LifecycleDeps& deps) {
  auto now = std::chrono::floor<std::chrono::seconds>(ctx.clock.now()).time_since_epoch().count();
  auto closed = closed_day(now, ctx.config.close_grace_ms, ctx.ds);
  if (!closed) {
    return failure("closed_day", closed.error().message);
  }
  Selection selection{*closed, ctx.options.day, ctx.options.include_open};
  auto result = once(deps, selection, ctx.enable_stop());
  if (result.status == OnceStatus::kPassError && result.error) {
    DiagLog diag{
        .level = "error", .component = "once", .op = "run_pass", .error = result.error->message};
    [[maybe_unused]] auto logged = deps.logger->write(diag.line(ctx.clock.now()));
  }
  const auto& s = result.summary;
  std::cout << go_json_dump(GoJson::object({{"event", "once_summary"},
                                            {"jobs", s.jobs},
                                            {"committed", s.committed},
                                            {"conflict", s.conflict},
                                            {"deferred", s.deferred},
                                            {"dropped", s.dropped}}))
                   .value()
            << '\n';
  return result.status == OnceStatus::kOk ? 0 : 1;
}
}  // namespace tiering::agent::cli
