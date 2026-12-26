// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <memory>

#include "tiering/agent/worker.h"
#include "tiering/error.h"

namespace tiering::agent {

class FaultHooks;

// Parses the fault hook environment variables when built with TIERING_FAULT_HOOKS=ON.
// Returns a null pointer when disabled or not configured.
Result<std::shared_ptr<FaultHooks>> init_fault_hooks_from_env();

// Returns true when fault hooks were compiled into this build.
bool fault_hooks_compiled() noexcept;

// Builds WorkerHooks bound to `hooks`, or empty hooks when `hooks` is null.
WorkerHooks fault_worker_hooks(const std::shared_ptr<FaultHooks>& hooks);

}  // namespace tiering::agent
