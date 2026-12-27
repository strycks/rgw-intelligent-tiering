// SPDX-License-Identifier: LGPL-2.1-or-later
#include <gtest/gtest.h>

#include <chrono>
#include <map>
#include <string>

#include "tiering/agent/worker.h"
#include "tiering/clock.h"
#include "tiering/error.h"
#include "tiering/fake_pools.h"
#include "tiering/tiering_state.h"
#include "tiering/transition.h"
#include "worker_env.h"

namespace tiering::agent::test {
namespace {
void prepare(Env& e, const std::string& path) {
  if (path == "no_data") {
    return;
  }
  // Keep lease expiry within the same evaluation day as the uninterrupted run.
  e.shared.day_seconds = 86400;
  e.clock.set_wall(WallTime(100 * 86400s + 20s));
  e.client.move = [&e](const TransitionRequest& req) {
    // A successful move survives a failure to commit the new state.
    e.client.object.storage_class = req.target_storage_class;
    return TransitionResponse{Out::kCompleted, 0, {}, 0, req.job_id, {}};
  };
  e.count(4);
  if (path == "transition") {
    e.count(1);
  }
  if (path == "resume") {
    e.seed({3, 0.5, 100, -1, 4, false, PendingTransition{1, "COLD", "0123456789abcdef"}});
    e.count(6);
  }
  if (path == "k0") {
    e.seed({1, 2, 100, 103, 3, false, {}});
  }
  if (path == "gc_wait") {
    e.dead(4, 102);
  }
  if (path == "gc") {
    e.shared.ingress_ids = {1, 2};
    e.count(2);
    e.count(2, 2);
    e.dead();
    e.client.answer(Out::kNotFound, -2);
  }
  if (path == "bucket_deleted") {
    e.client.answer(Out::kNotFound, -2002);
  }
  if (path == "tombstone") {
    e.client.answer(Out::kNotFound, -2);
  }
}

auto contents(Env& e, FakePool pool) {
  std::map<std::string, std::string> values;
  for (const auto& oid : e.pools.names(pool)) {
    auto value = e.pools.get(pool, oid, e.j.key);
    if (value) {
      values.emplace(oid, *value);
    }
  }
  return values;
}

void check_crashes(const std::string& path) {
  SCOPED_TRACE(path);
  Env clean;
  prepare(clean, path);
  ASSERT_EQ(clean.run().path, path);
  for (int cut = 1;; ++cut) {
    SCOPED_TRACE(cut);
    Env e;
    prepare(e, path);
    int writes = 0;
    auto fault = [&](auto, const FakeCall& c) -> Result<FakeAction> {
      if (writes >= cut) {
        return fail(ErrorKind::kTransient, "offline");
      }
      if (c.op != FakeOp::Read) {
        ++writes;
      }
      return FakeAction::Proceed;
    };
    for (auto* faults : {&e.state, &e.counters, &e.schedule, &e.control}) {
      for (auto op : {FakeOp::Read, FakeOp::Delete, FakeOp::Swap, FakeOp::Insert, FakeOp::RemoveKey,
                      FakeOp::MarkDeleted}) {
        faults->set_hook(op, fault);
      }
    }
    e.run();
    if (writes < cut) {
      EXPECT_GT(writes, 0);
      break;
    }
    EXPECT_TRUE(e.has(99) ||
                contents(e, FakePool::Schedule) == contents(clean, FakePool::Schedule));
    e.controls.invalidate(e.j.bucket);
    e.cache.erase(e.j.inflight_key());
    Worker restart(e.shared, e.resources());
    auto retry = restart.process(e.reserve());
    if (retry.path == "defer_pending") {
      EXPECT_EQ(retry.result, "deferred");
      EXPECT_TRUE(e.has(99));
      EXPECT_TRUE(e.current().pending);
      e.clock.advance(e.cfg.lease() + 1ms);
      retry = restart.process(e.reserve());
      EXPECT_EQ(retry.path, "resume");
      EXPECT_EQ(retry.transition_outcome, "ALREADY_IN_TARGET");
      EXPECT_EQ(e.client.moves, 1);
    }
    EXPECT_EQ(retry.result, "committed");
    for (auto pool : {FakePool::State, FakePool::Counter, FakePool::Schedule}) {
      EXPECT_EQ(contents(e, pool), contents(clean, pool));
    }
    EXPECT_EQ(e.pools.control()->read(e.j.bucket), clean.pools.control()->read(e.j.bucket).value());
  }
}

TEST(Recovery, RestartsAfterEachStoreWrite) {
  for (const auto* path : {"no_data", "bucket_deleted", "recalc", "k0", "gc_wait", "gc",
                           "tombstone", "transition", "resume"}) {
    check_crashes(path);
  }
}
}  // namespace
}  // namespace tiering::agent::test
