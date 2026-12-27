// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/agent/inspect.h"

#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <string>

#include "tiering/bucket_control.h"
#include "tiering/clock.h"
#include "tiering/error.h"
#include "tiering/fake_clock.h"
#include "tiering/fake_pools.h"
#include "tiering/tiering_state.h"

namespace tiering::agent {
namespace {
struct Inspect : testing::Test {
  FakePools pools;
  FakeClock clock{WallTime(std::chrono::seconds(6020))};
  decltype(pools.control()) control = pools.control();
  decltype(pools.state()) state = pools.state();
  decltype(pools.counter()) counter = pools.counter();
  decltype(pools.schedule()) schedule = pools.schedule();

  void SetUp() override {
    ASSERT_TRUE(control->create({"t", "b"}, BucketControl{"b", 0, 1, "ACTIVE", 1, {}}));
  }

  auto read() {
    return Inspector{*control, *state, *counter, *schedule, clock}.inspect(
        {{"t", "b"}, "k"}, std::array{1U, 2U}, 60, 15000);
  }
};

TEST_F(Inspect, ReportsEachFailedRead) {
  pools.set(FakePool::Schedule, "105.t.b.0.0", "k", "");
  auto check = [&](FakeFaults& faults, FakeOp op, const char* step) {
    faults.set_hook(op, [](auto, const FakeCall&) -> Result<FakeAction> {
      return fail(ErrorKind::kTransient, "failed");
    });
    auto result = read();
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().step, step);
    faults.set_hook(op, [](auto, const FakeCall&) { return FakeAction::Proceed; });
  };
  check(control->faults, FakeOp::Read, "read_control");
  check(state->faults, FakeOp::Read, "read_state");
  check(counter->faults, FakeOp::Read, "read_counter");
  check(schedule->faults, FakeOp::List, "list_schedule");
  check(schedule->faults, FakeOp::HasKey, "has_key");
  pools.set(FakePool::State, "t.b.0.0", "k", "broken");
  auto result = read();
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error().step, "read_state");
}

TEST_F(Inspect, ReportsInvalidCounter) {
  pools.set(FakePool::Counter, "t.b.0.1.0", "k", "invalid");
  auto result = read();
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error().step, "read_counter");
  EXPECT_EQ(result.error().message, "counter value invalid");
}

TEST_F(Inspect, ReportsTimeWhenGracePrecedesEpoch) {
  clock.set_wall(WallTime(std::chrono::seconds(5)));
  auto result = read();
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error().step, "time");
}

TEST_F(Inspect, ReadsPendingLeaseFromCurrentTenantShard) {
  ASSERT_TRUE(control->create({"tenant", "b"}, BucketControl{"b", 3, 8, "ACTIVE", 8, {}}));
  auto bytes =
      encode_tiering_state(TieringState{2, 1.5, 99, -1, 4, false,
                                        PendingTransition{6100000, "COLD", "0123456789abcdef"}})
          .value();
  pools.set(FakePool::State, "tenant.b.3.1", "l",
            {reinterpret_cast<const char*>(bytes.data()), bytes.size()});
  pools.set(FakePool::Schedule, "101.tenant.b.3.1", "l", "");
  pools.set(FakePool::Counter, "tenant.b.3.1.1", "l", "6");
  Inspector reader{*control, *state, *counter, *schedule, clock};
  auto result = reader.inspect({{"tenant", "b"}, "l"}, std::array{1U}, 60, 15000);
  ASSERT_TRUE(result);
  EXPECT_EQ(
      *result,
      R"({"event":"inspect","tenant":"tenant","bucket_instance":"b","shard_version":3,"shard":1,"key_hex":"6c",)"
      R"("state":{"generation":2,"score":1.5,"last_eval_day":99,"next_eval_day":-1,"last_cnt":4,"deleted":false,)"
      R"("pending":{"lease_until_unix_ms":6100000,"target":"COLD","job_id":"0123456789abcdef"}},)"
      R"("tot":6,"today":100,"closed_day":99,"schedule_days":[101]})");
}

TEST_F(Inspect, ShowsDeletedStateUntilGarbageCollection) {
  auto bytes = encode_tiering_state(TieringState{3, 0, 99, 105, 4, true, {}}).value();
  pools.set(FakePool::State, "t.b.0.0", "k",
            {reinterpret_cast<const char*>(bytes.data()), bytes.size()});
  EXPECT_TRUE(
      read().value().contains(R"("next_eval_day":105,"last_cnt":4,"deleted":true,"pending":null)"));
}

TEST_F(Inspect, SumsCountersAndSortsOnlyMatchingDays) {
  pools.set(FakePool::Counter, "t.b.0.1.0", "k", "9223372036854775807");
  pools.set(FakePool::Counter, "t.b.0.2.0", "k", "1");
  auto result = read();
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error().step, "read_counter");
  pools.set(FakePool::Counter, "t.b.0.1.0", "k", "10");
  pools.set(FakePool::Counter, "t.b.0.2.0", "k", "5");
  EXPECT_EQ(
      read().value(),
      R"({"event":"inspect","tenant":"t","bucket_instance":"b","shard_version":0,"shard":0,"key_hex":"6b","state":null,"tot":15,"today":100,"closed_day":99,"schedule_days":[]})");
  for (auto oid : {"105.t.b.0.0", "102.t.b.0.0", "104.t.b.0.0", "101.t.c.0.0", "103.t.b.1.0",
                   "100.t.b.0.1", "bad", "99.t.b.0.0"}) {
    pools.set(FakePool::Schedule, oid, "k", "");
  }
  pools.set(FakePool::Schedule, "106.t.b.0.0", "other", "");
  auto bytes = encode_tiering_state(TieringState{1, 0.1, 95, 99, 4, false, {}}).value();
  pools.set(FakePool::State, "t.b.0.0", "k",
            {reinterpret_cast<const char*>(bytes.data()), bytes.size()});
  auto line = read().value();
  EXPECT_TRUE(line.contains(R"("score":0.10000000000000001,)"));
  EXPECT_TRUE(line.ends_with(R"("schedule_days":[99,102,104,105]})"));
}
}  // namespace
}  // namespace tiering::agent
