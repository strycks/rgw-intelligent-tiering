// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/agent/inspect.h"

#include <iostream>

#include "commands.h"
#include "tiering/agent/worker.h"
#include "tiering/go_json.h"

namespace tiering::agent::cli {
int inspect(const Context& ctx, WorkerResources& stores) {
  Inspector reader{*stores.control, *stores.state, *stores.counters, *stores.schedule, ctx.clock};
  auto result = reader.inspect(ctx.options.object, ctx.ids, ctx.ds, ctx.config.close_grace_ms);
  if (!result) {
    const auto& e = result.error();
    std::cout << go_json_dump(
                     GoJson::object(
                         {{"event", "inspect_error"}, {"step", e.step}, {"error", e.message}}))
                     .value()
              << '\n';
    return 1;
  }
  std::cout << *result << '\n';
  return 0;
}
}  // namespace tiering::agent::cli
