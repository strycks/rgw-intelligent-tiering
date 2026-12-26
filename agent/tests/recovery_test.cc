// SPDX-License-Identifier: LGPL-2.1-or-later
#include <gtest/gtest.h>

#include <map>
#include <string>

#include "tiering/agent/worker.h"
#include "tiering/error.h"
#include "tiering/fake_pools.h"
#include "worker_env.h"

namespace tiering::agent::test {
namespace {
void prepare(Env& e, const std::string& path) {
  if (path == "no_data") {
    return;
  }
  e.count(4);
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
    EXPECT_EQ(retry.result, "committed");
    for (auto pool : {FakePool::State, FakePool::Counter, FakePool::Schedule}) {
      EXPECT_EQ(contents(e, pool), contents(clean, pool));
    }
    EXPECT_EQ(e.pools.control()->read(e.j.bucket), clean.pools.control()->read(e.j.bucket).value());
  }
}
TEST(Recovery, RestartsAfterEachStoreWrite) {
  for (const auto* path :
       {"no_data", "bucket_deleted", "recalc", "k0", "gc_wait", "gc", "tombstone"}) {
    check_crashes(path);
  }
}
}  // namespace
}  // namespace tiering::agent::test
