// SPDX-License-Identifier: LGPL-2.1-or-later
#ifndef RGW_TIER_TRANSITION_DAEMON_SAL_BACKEND_H_
#define RGW_TIER_TRANSITION_DAEMON_SAL_BACKEND_H_

#include <boost/intrusive_ptr.hpp>
#include <cstdint>
#include <memory>
#include <stop_token>
#include <string>
#include <vector>

#include "common/ceph_context.h"
#include "config.h"
#include "index_lookup.h"
#include "inflight.h"
#include "metrics.h"
#include "test_hooks.h"
#include "tiering/transition.h"

namespace rgw::sal {
class Driver;
}

namespace rgw::tier::transition {

struct SalRuntime;

struct SalContext {
  SalContext();
  ~SalContext();
  SalContext(const SalContext&) = delete;
  SalContext& operator=(const SalContext&) = delete;
  TestHooks hooks = TestHooks::from_env();
  std::vector<std::string> args_storage;
  std::vector<const char*> args;
  boost::intrusive_ptr<CephContext> cct;
  std::unique_ptr<SalRuntime> runtime;
  rgw::sal::Driver* driver{nullptr};
  uint32_t log_op_flags{0};
  const Config* config{nullptr};
};

// Initializes CephContext and SAL Driver from Config parameters.
int init_sal(const Config& cfg, SalContext* out_ctx, std::string* err_msg);

// Safely closes SAL Driver and releases CephContext.
void shutdown_sal(SalContext* ctx);

struct DiscoverResult {
  tiering::TransitionResponse response;
  LookupTrace trace;
};

struct TransitionResult {
  tiering::TransitionResponse response;
  std::string_view decision;
  LookupTrace trace;
  TransitionPhases phases;
};

// Executes DISCOVER operation and returns snapshot and lookup trace.
DiscoverResult execute_discover(SalContext* ctx, const tiering::TransitionRequest& req,
                                int worker_id);

// Executes TRANSITION operation and returns classified Outcome, decision, trace, and phases.
TransitionResult execute_transition(SalContext* ctx, const tiering::TransitionRequest& req,
                                    int worker_id, InflightSet& inflight, std::stop_token stop);

}  // namespace rgw::tier::transition

#endif  // RGW_TIER_TRANSITION_DAEMON_SAL_BACKEND_H_
