// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/fake_pools.h"

#include <gtest/gtest.h>

#include <array>
#include <barrier>
#include <cstddef>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "tiering/bucket_control.h"
#include "tiering/error.h"
#include "tiering/store.h"

namespace tiering {
namespace {

template <class T>
void expect_failure(const Result<T>& result, ErrorKind kind) {
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error().kind, kind);
}

FakeAction lose_reply(std::size_t, const FakeCall&) { return FakeAction::LoseReply; }

TEST(FakePools, RejectsEmptyDesiredStateBeforeCallingHooks) {
  FakePools pools;
  auto writer = pools.state();
  expect_failure(writer->compare_and_swap("s", "k", "", ""), ErrorKind::kInvalid);
  EXPECT_EQ(writer->faults.calls(FakeOp::Swap), 0U);
  EXPECT_TRUE(pools.names(FakePool::State).empty());
}

TEST(FakePools, HooksCanRaceAnotherInstanceAndLoseAReply) {
  FakePools pools;
  auto writer = pools.state();
  auto other = pools.state();
  writer->faults.set_hook(
      FakeOp::Swap, [&](std::size_t number, const FakeCall& call) -> Result<FakeAction> {
        if (number == 1) {
          EXPECT_TRUE(other->compare_and_swap(call.oid, call.key, "", "winner"));
          return FakeAction::Proceed;
        }
        if (number == 2) {
          return fail(ErrorKind::kTransient, "busy");
        }
        return FakeAction::LoseReply;
      });
  expect_failure(writer->compare_and_swap("o", "k", "", "v"), ErrorKind::kConflict);
  expect_failure(writer->compare_and_swap("o", "k", "winner", "v"), ErrorKind::kTransient);
  EXPECT_EQ(pools.get(FakePool::State, "o", "k"), "winner");
  expect_failure(writer->compare_and_swap("o", "k", "winner", "v"), ErrorKind::kUnknownOutcome);
  const auto current = other->read("o", "k");
  ASSERT_TRUE(current);
  EXPECT_EQ(*current, "v");
  EXPECT_EQ(writer->faults.calls(FakeOp::Swap), 3U);
  EXPECT_EQ(other->faults.calls(FakeOp::Swap), 1U);
  EXPECT_EQ(pools.names(FakePool::State), std::vector<std::string>{"o"});
}

TEST(FakePools, InvalidAndEmptyRequestsDoNotReachHooks) {
  FakePools pools;
  auto state = pools.state();
  auto counter = pools.counter();
  auto control = pools.control();
  auto schedule = pools.schedule();
  auto mode = pools.mode();
  expect_failure(state->read(std::string("x\0y", 3), "key"), ErrorKind::kPermanent);
  expect_failure(state->compare_and_delete("s", "k", ""), ErrorKind::kInvalid);
  expect_failure(counter->compare_and_delete("s", "k", ""), ErrorKind::kInvalid);
  expect_failure(counter->compare_and_swap("c", {}), ErrorKind::kInvalid);
  expect_failure(control->create({"", "b"}, {}), ErrorKind::kInvalid);
  expect_failure(control->mark_deleted({"", "b"}, -1), ErrorKind::kInvalid);
  expect_failure(mode->write_day_seconds(0), ErrorKind::kInvalid);
  expect_failure(schedule->remove_object_if_version("o", 0), ErrorKind::kInvalid);
  EXPECT_TRUE(schedule->insert("o", {}));
  EXPECT_TRUE(counter->read("c", {}));
  std::stop_source stop;
  stop.request_stop();
  expect_failure(state->list_objects({}, stop.get_token()), ErrorKind::kCancelled);
  EXPECT_EQ(state->faults.calls(FakeOp::Read), 0U);
  EXPECT_EQ(state->faults.calls(FakeOp::List), 0U);
  EXPECT_EQ(state->faults.calls(FakeOp::Delete), 0U);
  EXPECT_EQ(counter->faults.calls(FakeOp::Read), 0U);
  EXPECT_EQ(counter->faults.calls(FakeOp::Delete), 0U);
  EXPECT_EQ(counter->faults.calls(FakeOp::Swap), 0U);
  EXPECT_EQ(control->faults.calls(FakeOp::Create), 0U);
  EXPECT_EQ(control->faults.calls(FakeOp::MarkDeleted), 0U);
  EXPECT_EQ(schedule->faults.calls(FakeOp::Insert), 0U);
  EXPECT_EQ(schedule->faults.calls(FakeOp::RemoveIfVersion), 0U);
  EXPECT_EQ(mode->faults.calls(FakeOp::WriteDaySeconds), 0U);
}

TEST(FakePools, LostReadAndListingRepliesAreTransient) {
  FakePools pools;
  auto state = pools.state();
  auto schedule = pools.schedule();
  pools.set(FakePool::State, "s", "k", "value");
  for (auto op : {FakeOp::Read, FakeOp::Page, FakeOp::List}) {
    state->faults.set_hook(op, lose_reply);
  }
  schedule->faults.set_hook(FakeOp::HasKey, lose_reply);
  expect_failure(state->read("s", "k"), ErrorKind::kTransient);
  expect_failure(state->read_page("s", "", 2), ErrorKind::kTransient);
  expect_failure(schedule->has_key("s", "k"), ErrorKind::kTransient);
  int visits = 0;
  expect_failure(state->list_objects(
                     [&](std::string_view) -> Result<void> {
                       ++visits;
                       return {};
                     },
                     {}),
                 ErrorKind::kTransient);
  EXPECT_EQ(visits, 0);
  EXPECT_EQ(state->faults.calls(FakeOp::Page), 1U);
}

TEST(FakePools, LostWriteRepliesStillApplyCreatesAndRemovals) {
  FakePools pools;
  auto control = pools.control();
  auto schedule = pools.schedule();
  auto state = pools.state();
  control->faults.set_hook(FakeOp::Create, lose_reply);
  state->faults.set_hook(FakeOp::Remove, lose_reply);
  schedule->faults.set_hook(FakeOp::RemoveIfVersion, lose_reply);
  const BucketControl record{"name", 0, 64, "ACTIVE", 64, std::nullopt};
  expect_failure(control->create({"", "b"}, record), ErrorKind::kUnknownOutcome);
  EXPECT_EQ(control->read({"", "b"}), record);
  pools.set(FakePool::State, "s", "key", "value");
  expect_failure(state->remove_object("s"), ErrorKind::kUnknownOutcome);
  EXPECT_TRUE(pools.names(FakePool::State).empty());
  pools.set(FakePool::Schedule, "o", "key", "1");
  auto page = schedule->read_page("o", "", 1);
  ASSERT_TRUE(page);
  expect_failure(schedule->remove_object_if_version("o", page->version),
                 ErrorKind::kUnknownOutcome);
  EXPECT_TRUE(pools.names(FakePool::Schedule).empty());
}

TEST(FakePools, StatePageHookCanFailJustOneCall) {
  FakePools pools;
  auto state = pools.state();
  pools.set(FakePool::State, "s", "b", "value");
  state->faults.set_hook(FakeOp::Page,
                         [](std::size_t number, const FakeCall& call) -> Result<FakeAction> {
                           EXPECT_EQ(call.oid, "s");
                           EXPECT_EQ(call.key, "a");
                           EXPECT_EQ(call.max, 5U);
                           if (number == 1) {
                             return fail(ErrorKind::kTransient, "busy");
                           }
                           return FakeAction::Proceed;
                         });
  expect_failure(state->read_page("s", "a", 5), ErrorKind::kTransient);
  auto page = state->read_page("s", "a", 5);
  ASSERT_TRUE(page);
  EXPECT_EQ(page->entries, (std::vector<KeyValue>{{"b", "value"}}));
  EXPECT_EQ(state->faults.calls(FakeOp::Page), 2U);
}

TEST(FakePools, ScheduleHooksCanReenterAndRejectVersionedRemoval) {
  FakePools pools;
  auto store = pools.schedule();
  store->faults.set_hook(FakeOp::Page,
                         [&](std::size_t number, const FakeCall& call) -> Result<FakeAction> {
                           EXPECT_EQ(call.oid, "o");
                           EXPECT_EQ(call.key, "a");
                           EXPECT_EQ(call.max, 2U);
                           if (number == 1) {
                             EXPECT_TRUE(store->insert(call.oid, std::array<std::string, 1>{"b"}));
                             return FakeAction::Proceed;
                           }
                           return fail(ErrorKind::kPermanent, "page failed");
                         });
  auto page = store->read_page("o", "a", 2);
  ASSERT_TRUE(page);
  EXPECT_EQ(page->keys, std::vector<std::string>{"b"});
  expect_failure(store->read_page("o", "a", 2), ErrorKind::kPermanent);
  EXPECT_EQ(store->faults.calls(FakeOp::Page), 2U);
  store->faults.set_hook(FakeOp::RemoveIfVersion,
                         [&](std::size_t number, const FakeCall& call) -> Result<FakeAction> {
                           EXPECT_EQ(number, 1U);
                           EXPECT_EQ(call.oid, "o");
                           EXPECT_EQ(call.version, page->version);
                           return fail(ErrorKind::kTransient, "busy");
                         });
  expect_failure(store->remove_object_if_version("o", page->version), ErrorKind::kTransient);
  EXPECT_EQ(store->faults.calls(FakeOp::RemoveIfVersion), 1U);
  EXPECT_EQ(store->has_key("o", "b"), true);
}

TEST(FakePools, RawDataIsIsolatedBetweenPools) {
  FakePools pools;
  pools.set(FakePool::State, "o", "k", "state");
  pools.set(FakePool::Counter, "o", "k", "007");
  EXPECT_EQ(pools.get(FakePool::State, "o", "k"), "state");
  EXPECT_EQ(pools.get(FakePool::Counter, "o", "k"), "007");
  EXPECT_FALSE(pools.get(FakePool::Schedule, "o", "k"));
  EXPECT_TRUE(pools.names(FakePool::Schedule).empty());
  EXPECT_EQ(pools.names(FakePool::State), std::vector<std::string>{"o"});
  EXPECT_EQ(pools.names(FakePool::Counter), std::vector<std::string>{"o"});
}

TEST(FakePools, ConcurrentWritersHaveOneWinner) {
  FakePools pools;
  std::barrier ready(2);
  std::array<Result<void>, 2> results;
  auto write = [&](std::size_t index) {
    auto store = pools.state();
    ready.arrive_and_wait();
    results[index] = store->compare_and_swap("o", "k", "", std::to_string(index));
  };
  std::jthread first(write, 0U);
  std::jthread second(write, 1U);
  first.join();
  second.join();
  const std::size_t winner = results[0] ? 0 : 1;
  ASSERT_TRUE(results[winner]);
  expect_failure(results[1 - winner], ErrorKind::kConflict);
  EXPECT_EQ(pools.get(FakePool::State, "o", "k"), std::to_string(winner));
}
}  // namespace
}  // namespace tiering
