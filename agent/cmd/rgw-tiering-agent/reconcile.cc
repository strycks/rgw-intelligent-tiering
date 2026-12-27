// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/agent/reconcile.h"

#include <iostream>

#include "commands.h"
#include "tiering/agent/worker.h"

namespace tiering::agent::cli {
int reconcile(const Context& ctx, WorkerResources& stores) {
  Reconciler rec{ctx.config,    ctx.ds,           ctx.ids,          ctx.clock,
                 *stores.state, *stores.counters, *stores.schedule, *stores.control};
  auto result = rec.run(ctx.options.dry, std::cout);
  if (!result) {
    std::cout << result.error().summary.line().value();
    return failure("reconcile_run", result.error().error.message);
  }
  return 0;
}
}  // namespace tiering::agent::cli
