// SPDX-License-Identifier: LGPL-2.1-or-later
#include <cstdint>
#include <memory>
#include <stop_token>
#include <system_error>
#include <utility>
#include <vector>

#include "commands.h"
#include "runtime.h"
#include "tiering/agent/assembly.h"
#include "tiering/agent/job.h"
#include "tiering/agent/lane.h"
#include "tiering/agent/lifecycle.h"
#include "tiering/agent/scheduler.h"
#include "tiering/agent/worker.h"
#include "tiering/rados_names.h"

namespace tiering::agent::cli {
int execute(const Context& ctx) {
  try {
    const auto& c = ctx.config;
    const bool daemon = ctx.options.command == Command::Run;
    auto make_store = [&] { return ctx.schedule_store(); };
    auto schedule = make_store();
    if (!schedule) {
      return failure("open_stores", schedule.error().message);
    }
    std::vector<WorkerResources> stores;
    for (std::int64_t i = 0; i < c.worker_count + c.transition_lane_size; ++i) {
      auto resources = ctx.stores();
      if (!resources) {
        return failure("open_stores", resources.error().message);
      }
      stores.push_back(std::move(*resources));
    }
    Runtime rt{ctx};
    JobQueue queue(static_cast<int>(c.queue_capacity));
    ScanAndReaper background;
    std::stop_token stop;
    if (daemon) {
      [[maybe_unused]] auto logged = rt.logger.write(
          make_startup_log(c, ctx.ds, effective_namespace(c.base_namespace, ctx.ds), ctx.ids)
              .line());
      auto opened = build_scan_and_reaper(c, make_store, ctx.clock, rt.metrics, &rt.logger);
      if (!opened) {
        return failure("open_stores", opened.error().message);
      }
      background = std::move(*opened);
      stop = ctx.enable_stop();
    }
    Scheduler scheduler({c, ctx.ds, ctx.clock, std::move(*schedule),
                         std::move(background.scan_stores), queue, rt.inflight, &rt.metrics,
                         &rt.logger, background.reaper.get(), rt.guard.as_guard()});
    const auto& hooks = ctx.options.hooks;
    TransitionLane lane(
        rt.shared,
        [&] {
          auto resources = std::move(stores.back());
          stores.pop_back();
          return resources;
        },
        hooks);
    std::vector<std::unique_ptr<Worker>> workers;
    LifecycleDeps deps{c,         ctx.clock,   scheduler,  background.reaper.get(),
                       {},        &lane,       queue,      rt.inflight,
                       rt.shared, &rt.metrics, &rt.logger, rt.guard.drop_log.get()};
    for (auto& resources : stores) {
      workers.push_back(std::make_unique<Worker>(rt.shared, std::move(resources), hooks));
      deps.workers.push_back(workers.back().get());
    }
    if (!daemon) {
      return run_once(ctx, deps);
    }
    auto result = run(deps, stop);
    if (!result) {
      return failure("run", result.error().message);
    }
    [[maybe_unused]] auto logged =
        rt.logger.write(rt.metrics
                            .snapshot(ctx.clock.now(), static_cast<std::int64_t>(queue.size()),
                                      static_cast<std::int64_t>(rt.inflight.size()))
                            .line());
    return 0;
  } catch (const std::system_error& error) {
    return failure("threads", error.what());
  }
}
}  // namespace tiering::agent::cli
