// SPDX-License-Identifier: LGPL-2.1-or-later
#include <utility>

#include "commands.h"
#include "runtime.h"
#include "tiering/agent/job.h"
#include "tiering/agent/worker.h"
#include "tiering/rados_names.h"

namespace tiering::agent::cli {
int evaluate(const Context& ctx, WorkerResources stores) {
  Runtime runtime{ctx};
  const auto& [bucket, key] = ctx.options.object;
  Job job{-1, bucket, 0, 0, key};
  if (auto ctl = stores.control->read(bucket); ctl && ctl->num_shards > 0) {
    job.shard_version = ctl->shard_version;
    job.shard = object_shard_id(djb32(key), ctl->num_shards);
  }
  Worker worker(runtime.shared, std::move(stores), ctx.options.hooks);
  auto reserved = runtime.inflight.reserve(std::move(job));
  if (!reserved) {
    return failure("eval", "duplicate job");
  }
  worker.process(std::move(*reserved));
  return 0;
}
}  // namespace tiering::agent::cli
