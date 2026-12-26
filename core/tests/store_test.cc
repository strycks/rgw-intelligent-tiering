// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/store.h"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include "tiering/bucket_control.h"
#include "tiering/error.h"
#include "tiering/fake_pools.h"
#include "tiering/identity.h"
#include "tiering/rados_names.h"

namespace tiering {
namespace {

template <class T>
void expect_error(const Result<T>& result, ErrorKind kind) {
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().kind, kind);
}

void expect_value(const Result<std::optional<std::string>>& result,
                  const std::optional<std::string>& expected) {
  ASSERT_TRUE(result);
  EXPECT_EQ(*result, expected);
}

class Stores : public testing::Test {
 protected:
  FakePools pools;
  std::unique_ptr<StateStore> state = pools.state();
  std::unique_ptr<CounterStore> counter = pools.counter();
  std::unique_ptr<ControlStore> control = pools.control();
  std::unique_ptr<ScheduleStore> schedule = pools.schedule();
  std::unique_ptr<ModeStore> mode = pools.mode();
};

TEST_F(Stores, EmptyComparisonMatchesAbsentOrEmptyState) {
  expect_value(state->read("s", "a"), std::optional<std::string>{});
  expect_error(state->compare_and_swap("s", "a", "old", "v"), ErrorKind::kNotFound);
  expect_error(state->compare_and_delete("s", "a", "old"), ErrorKind::kNotFound);
  ASSERT_TRUE(state->compare_and_swap("s", "a", "", "v"));
  expect_error(state->compare_and_swap("s", "a", "", "new"), ErrorKind::kConflict);
  expect_error(state->compare_and_delete("s", "b", "v"), ErrorKind::kConflict);
  expect_error(state->compare_and_swap("s", "b", "", ""), ErrorKind::kInvalid);
  pools.set(FakePool::State, "s", "b", "");
  ASSERT_TRUE(state->compare_and_swap("s", "b", "", "new"));
  expect_value(state->read("s", "b"), "new");
  ASSERT_TRUE(state->compare_and_swap("s", "a", "v", "next"));
  expect_error(state->compare_and_delete("s", "a", "v"), ErrorKind::kConflict);
  ASSERT_TRUE(state->compare_and_delete("s", "a", "next"));
  expect_value(state->read("s", "a"), std::optional<std::string>{});
  EXPECT_TRUE(state->remove_object("s"));
  EXPECT_TRUE(state->remove_object("s"));
}

TEST_F(Stores, CounterBatchComparesRawValuesBeforeAnyWrite) {
  using Update = CounterStore::Update;
  const std::array<std::string, 3> keys{"a", "b", "missing"};
  expect_error(counter->compare_and_delete("c", "a", "1"), ErrorKind::kNotFound);
  auto empty = counter->read("c", keys);
  ASSERT_TRUE(empty);
  EXPECT_TRUE(empty->empty());
  ASSERT_TRUE(counter->compare_and_swap("c", std::array{Update{"a", "", 1}, Update{"b", "", 2}}));
  expect_error(counter->compare_and_swap("c", std::array{Update{"a", "1", 3}, Update{"b", "0", 4}}),
               ErrorKind::kConflict);
  auto values = counter->read("c", keys);
  ASSERT_TRUE(values);
  EXPECT_EQ(values->size(), 2U);
  EXPECT_EQ(values->at("a"), "1");
  EXPECT_EQ(values->at("b"), "2");
  ASSERT_TRUE(counter->compare_and_swap("c", std::array{Update{"a", "1", 3}, Update{"b", "2", 4}}));
  expect_error(counter->compare_and_delete("c", "a", "1"), ErrorKind::kConflict);
  EXPECT_TRUE(counter->compare_and_delete("c", "a", "3"));
  expect_error(counter->compare_and_delete("c", "a", "3"), ErrorKind::kConflict);
  auto page = counter->read_page("c", "", 1);
  ASSERT_TRUE(page);
  EXPECT_EQ(page->entries, (std::vector<KeyValue>{{"b", "4"}}));
  EXPECT_FALSE(page->more);
  EXPECT_TRUE(counter->remove_object("c"));
  EXPECT_TRUE(counter->remove_object("c"));
}

TEST_F(Stores, BinaryPagesResumeAfterTheWholeKey) {
  const std::array<std::string, 3> keys{"a", std::string("a\0b", 3), "a\xff"};
  auto empty = state->read_page("s", "", 2);
  ASSERT_TRUE(empty);
  EXPECT_TRUE(empty->entries.empty());
  EXPECT_FALSE(empty->more);
  for (const auto& key : keys) {
    ASSERT_TRUE(state->compare_and_swap("s", key, "", key));
  }
  auto first = state->read_page("s", "", 2);
  ASSERT_TRUE(first);
  EXPECT_TRUE(first->more);
  EXPECT_EQ(first->entries, (std::vector<KeyValue>{{keys[0], keys[0]}, {keys[1], keys[1]}}));
  auto last = state->read_page("s", keys[1], 1);
  ASSERT_TRUE(last);
  EXPECT_FALSE(last->more);
  EXPECT_EQ(last->entries, (std::vector<KeyValue>{{keys[2], keys[2]}}));
  for (const auto& key : keys) {
    EXPECT_TRUE(state->compare_and_delete("s", key, key));
  }
  expect_error(state->read(std::string("o\0x", 3), "k"), ErrorKind::kPermanent);
}

TEST_F(Stores, VersionProtectsConcurrentInsertAndRecreation) {
  const std::array<std::string, 2> keys{"a", "b"};
  auto missing = schedule->read_page("o", "", 2);
  ASSERT_TRUE(missing);
  EXPECT_EQ(missing->version, 0U);
  EXPECT_TRUE(missing->keys.empty());
  EXPECT_FALSE(missing->more);
  ASSERT_TRUE(schedule->remove_object_if_version("o", 1));
  ASSERT_TRUE(schedule->insert("o", keys));
  ASSERT_TRUE(schedule->insert("o", keys));
  auto first = schedule->read_page("o", "", 2);
  ASSERT_TRUE(first);
  EXPECT_EQ(first->keys, (std::vector<std::string>{"a", "b"}));
  EXPECT_FALSE(first->more);
  EXPECT_GT(first->version, 0U);
  ASSERT_TRUE(schedule->insert("o", std::array<std::string, 1>{"c"}));
  expect_error(schedule->remove_object_if_version("o", first->version), ErrorKind::kConflict);
  auto next = schedule->read_page("o", "", 2);
  ASSERT_TRUE(next);
  EXPECT_TRUE(next->more);
  EXPECT_GT(next->version, first->version);
  EXPECT_EQ(schedule->has_key("o", "c"), true);
  ASSERT_TRUE(schedule->remove_key("o", "c"));
  EXPECT_EQ(schedule->has_key("o", "c"), false);
  ASSERT_TRUE(schedule->remove_object("o"));
  ASSERT_TRUE(schedule->insert("o", keys));
  expect_error(schedule->remove_object_if_version("o", next->version), ErrorKind::kConflict);
  auto fresh = schedule->read_page("o", "a", 2);
  ASSERT_TRUE(fresh);
  EXPECT_EQ(fresh->keys, std::vector<std::string>{"b"});
  EXPECT_GT(fresh->version, next->version);
  EXPECT_TRUE(schedule->remove_object_if_version("o", fresh->version));
  EXPECT_TRUE(schedule->remove_object_if_version("o", fresh->version));
  EXPECT_EQ(schedule->has_key("o", "b"), false);
}

TEST_F(Stores, ControlChangesOnlyAllowedFieldsAndStatuses) {
  expect_error(control->rename({"", "missing"}, "name"), ErrorKind::kNotFound);
  expect_error(control->read({"", "missing"}), ErrorKind::kNotFound);
  for (auto status : {kControlStatusActive, kControlStatusResharding, kControlStatusDeleted,
                      kControlStatusPurged}) {
    const BucketId bucket{"tenant", std::string(status)};
    BucketControl record{"name", 1, 64, std::string(status), 128, std::nullopt};
    if (status == kControlStatusDeleted || status == kControlStatusPurged) {
      record.deleted_day = 7;
    }
    ASSERT_TRUE(control->create(bucket, record)) << status;
    ASSERT_TRUE(control->rename(bucket, "new"));
    expect_error(control->create(bucket, record), ErrorKind::kConflict);
    record.bucket_name = "new";
    EXPECT_EQ(control->read(bucket), record);
    if (status == kControlStatusActive) {
      expect_error(control->mark_purged(bucket), ErrorKind::kConflict);
      ASSERT_TRUE(control->mark_deleted(bucket, 8));
      record.reshard_status = kControlStatusDeleted;
      record.deleted_day = 8;
    } else {
      expect_error(control->mark_deleted(bucket, 8), ErrorKind::kConflict);
      if (status == kControlStatusDeleted) {
        ASSERT_TRUE(control->mark_purged(bucket));
        record.reshard_status = kControlStatusPurged;
      } else {
        expect_error(control->mark_purged(bucket), ErrorKind::kConflict);
      }
    }
    EXPECT_EQ(control->read(bucket), record);
  }
}

TEST_F(Stores, ModeDefaultsAndPersists) {
  EXPECT_EQ(mode->read_day_seconds(), 86400);
  ASSERT_TRUE(mode->write_day_seconds(60));
  EXPECT_EQ(mode->read_day_seconds(), 60);
}

TEST_F(Stores, ListingStopsOnVisitorFailureOrCancellation) {
  ASSERT_TRUE(state->compare_and_swap("a", "key", "", "v"));
  ASSERT_TRUE(state->compare_and_swap("b", "key", "", "v"));
  int calls = 0;
  expect_error(state->list_objects(
                   [&](std::string_view) -> Result<void> {
                     ++calls;
                     return fail(ErrorKind::kInvalid, "visitor failed");
                   },
                   {}),
               ErrorKind::kInvalid);
  EXPECT_EQ(calls, 1);
  std::stop_source source;
  expect_error(state->list_objects(
                   [&](std::string_view) -> Result<void> {
                     ++calls;
                     source.request_stop();
                     return {};
                   },
                   source.get_token()),
               ErrorKind::kCancelled);
  EXPECT_EQ(calls, 2);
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
  expect_error(writer->compare_and_swap("o", "k", "", "v"), ErrorKind::kConflict);
  expect_error(writer->compare_and_swap("o", "k", "winner", "v"), ErrorKind::kTransient);
  EXPECT_EQ(pools.get(FakePool::State, "o", "k"), "winner");
  expect_error(writer->compare_and_swap("o", "k", "winner", "v"), ErrorKind::kUnknownOutcome);
  expect_value(other->read("o", "k"), std::optional<std::string>("v"));
  EXPECT_EQ(writer->faults.calls(FakeOp::Swap), 3U);
  EXPECT_EQ(other->faults.calls(FakeOp::Swap), 1U);
  EXPECT_EQ(pools.names(FakePool::State), std::vector<std::string>{"o"});
}

TEST(FakePools, PreservesMalformedCounterBytesAndRejectsMalformedRecords) {
  FakePools pools;
  pools.set(FakePool::Counter, "c", "k", "007");
  pools.set(FakePool::Counter, "c", "empty", "");
  auto counters = pools.counter();
  using Update = CounterStore::Update;
  ASSERT_TRUE(counters->compare_and_swap("c", std::array{Update{"empty", "", 1}}));
  EXPECT_EQ(pools.get(FakePool::Counter, "c", "empty"), "1");
  ASSERT_TRUE(counters->compare_and_swap("c", std::array{Update{"k", "007", 8}}));
  EXPECT_EQ(pools.get(FakePool::Counter, "c", "k"), "8");
  pools.set(FakePool::Control, ".b", "bucket_name", "bad");
  expect_error(pools.control()->read({"", "b"}), ErrorKind::kInvalid);
  pools.set(FakePool::Mode, std::string(kModeOid), std::string(kModeKeyDaySeconds), "00");
  expect_error(pools.mode()->read_day_seconds(), ErrorKind::kInvalid);
}

}  // namespace
}  // namespace tiering
