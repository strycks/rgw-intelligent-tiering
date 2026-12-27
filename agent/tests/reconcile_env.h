// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once
#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <memory>
#include <sstream>
#include <string>

#include "tiering/agent/config.h"
#include "tiering/agent/reconcile.h"
#include "tiering/bucket_control.h"
#include "tiering/clock.h"
#include "tiering/fake_clock.h"
#include "tiering/fake_pools.h"
#include "tiering/store.h"
#include "tiering/tiering_state.h"

namespace tiering::agent::test {
struct ReconcileEnv {
  Config config;
  FakeClock clock{WallTime(std::chrono::seconds(6000))};
  FakePools pools;
  std::unique_ptr<FakeStore<ControlStore>> control = pools.control();
  std::unique_ptr<FakeStore<StateStore>> state = pools.state();
  std::unique_ptr<FakeStore<CounterStore>> counter = pools.counter();
  std::unique_ptr<FakeStore<ScheduleStore>> schedule = pools.schedule();
  Reconciler rec{config, 60, {1, 2, 3}, clock, *state, *counter, *schedule, *control};
  std::ostringstream out;

  void check_tokens() {
    config.reconcile_ops_per_sec = 1;
    auto watch = [this](FakeFaults& faults, FakePool pool) {
      for (auto op : {FakeOp::List, FakeOp::Read, FakeOp::Page, FakeOp::Insert, FakeOp::Remove,
                      FakeOp::MarkPurged}) {
        faults.set_hook(op, [this, pool](auto, const FakeCall& call) {
          // The initial token is free. Each subsequent token costs one second.
          EXPECT_EQ(clock.steady_now(), SteadyTime(expected_delay)) << call.oid;
          ++expected_delay;
          if (call.op == FakeOp::List) {
            expected_delay += std::chrono::seconds(pools.names(pool).size() / 1000);
          }
          return FakeAction::Proceed;
        });
      }
    };
    watch(control->faults, FakePool::Control);
    watch(counter->faults, FakePool::Counter);
    watch(state->faults, FakePool::State);
    watch(schedule->faults, FakePool::Schedule);
  }

  std::chrono::seconds expected_delay{};

  void active(const std::string& b = "b", const std::string& tenant = "") {
    ASSERT_TRUE(control->create({tenant, b}, BucketControl{b, 0, 1, "ACTIVE", 1, {}}));
  }

  void count(const std::string& key, const std::string& value = "1",
             const std::string& oid = ".b.0.1.0") {
    pools.set(FakePool::Counter, oid, key, value);
  }

  void last(const std::string& key, std::int64_t n, bool deleted = false) {
    auto bytes = encode_tiering_state(TieringState{1, 0, 1, 2, n, deleted, {}}).value();
    pools.set(FakePool::State, ".b.0.0", key,
              {reinterpret_cast<const char*>(bytes.data()), bytes.size()});
  }

  ReconcileSummary run(bool dry = false) {
    out.str("");
    auto result = rec.run(dry, out);
    EXPECT_TRUE(result);
    return result.value_or(ReconcileSummary{});
  }
};
}  // namespace tiering::agent::test
