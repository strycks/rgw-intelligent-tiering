// SPDX-License-Identifier: LGPL-2.1-or-later
#include <memory>

#include "tiering/agent/fault_hooks.h"
#include "tiering/agent/worker.h"
#include "tiering/error.h"

namespace tiering::agent {

Result<std::shared_ptr<FaultHooks>> init_fault_hooks_from_env() {
  return std::shared_ptr<FaultHooks>{};
}

bool fault_hooks_compiled() noexcept { return false; }

WorkerHooks fault_worker_hooks(const std::shared_ptr<FaultHooks>& /*hooks*/) { return {}; }

}  // namespace tiering::agent
