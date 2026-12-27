// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/agent/countersum.h"

#include <gtest/gtest.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include "tiering/agent/job.h"
#include "tiering/error.h"
#include "tiering/fake_pools.h"
#include "tiering/store.h"

namespace tiering::agent {
namespace {
constexpr std::array<std::uint32_t, 3> kIds{9, 4, 7};

Job job() { return {1, {"t", "b"}, 2, 5, "key"}; }

TEST(CounterSum, PreservesMissingAndRawValues) {
  FakePools pools;
  auto store = pools.counter();
  pools.set(FakePool::Counter, "t.b.2.4.5", "key", "5");
  pools.set(FakePool::Counter, "t.b.2.7.5", "key", "7");
  auto snap = take_snapshot(*store, kIds, job());
  ASSERT_TRUE(snap);
  EXPECT_EQ(snap->total, 12);
  ASSERT_EQ(snap->items.size(), 3U);
  EXPECT_FALSE(snap->items[0].raw);
  EXPECT_EQ(snap->items[0].value, 0);
  EXPECT_EQ(snap->items[1].ingress_id, 4U);
  EXPECT_EQ(snap->items[1].oid, "t.b.2.4.5");
  EXPECT_EQ(snap->items[1].raw, "5");
  EXPECT_EQ(snap->items[1].value, 5);
  EXPECT_EQ(snap->items[2].value, 7);
  auto single = take_snapshot(*store, std::array{4U}, job());
  ASSERT_TRUE(single);
  EXPECT_EQ(single->total, 5);
  EXPECT_EQ(single->items.size(), 1U);
  auto empty = take_snapshot(*store, {}, job());
  ASSERT_TRUE(empty);
  EXPECT_TRUE(empty->items.empty());
  EXPECT_EQ(empty->total, 0);
}

TEST(CounterSum, SeparatesInvalidOverflowAndStoreErrors) {
  FakePools pools;
  auto store = pools.counter();
  pools.set(FakePool::Counter, "t.b.2.9.5", "key", "9223372036854775807");
  for (auto raw : {"00", "", "-1", "1"}) {
    pools.set(FakePool::Counter, "t.b.2.4.5", "key", raw);
    auto snap = take_snapshot(*store, kIds, job());
    ASSERT_FALSE(snap);
    EXPECT_EQ(snap.error().problem,
              std::string_view(raw) == "1" ? SnapshotProblem::Overflow : SnapshotProblem::Invalid);
  }
  store->faults.set_hook(FakeOp::Read, [](auto, const FakeCall& call) -> Result<FakeAction> {
    if (call.oid == "t.b.2.4.5") {
      return fail(ErrorKind::kPermanent, "denied", EACCES);
    }
    return FakeAction::Proceed;
  });
  auto snap = take_snapshot(*store, kIds, job());
  ASSERT_FALSE(snap);
  EXPECT_EQ(snap.error().problem, SnapshotProblem::Store);
  EXPECT_EQ(snap.error().oid, "t.b.2.4.5");
  const auto& cause = snap.error().cause;
  if (!cause) {
    FAIL();
  }
  EXPECT_EQ(cause->kind, ErrorKind::kPermanent);
  EXPECT_EQ(cause->code, EACCES);
  EXPECT_EQ(store->faults.calls(FakeOp::Read), 15U);
}

// Model the entire batch being submitted before any operation finishes.
struct ReverseReads final : CounterStore {
  using Fields = std::map<std::string, std::string>;
  std::array<ReadResult, 3> responses{};
  std::size_t pending = 0;

  std::vector<ReadResult> read_each(std::span<const std::string> oids,
                                    std::string_view key) override {
    EXPECT_EQ(key, "key");
    EXPECT_EQ(oids.size(), responses.size());
    std::vector<ReadResult> slots(oids.size());
    pending = oids.size();
    while (pending > 0) {
      --pending;
      slots[pending] = responses.at(pending);
    }
    return slots;
  }

  Result<Fields> read(std::string_view, std::span<const std::string>) override {
    ADD_FAILURE();
    return Fields{};
  }

  Result<Page<KeyValue>> read_page(std::string_view, std::string_view, std::size_t) override {
    ADD_FAILURE();
    return Page<KeyValue>{};
  }

  Result<void> list_objects(const ObjectVisitor&, std::stop_token) override {
    ADD_FAILURE();
    return {};
  }

  Result<void> compare_and_swap(std::string_view, std::span<const Update>) override {
    ADD_FAILURE();
    return {};
  }

  std::vector<Result<void>> compare_and_delete_each(std::span<const Deletion>,
                                                    std::string_view) override {
    ADD_FAILURE();
    return {};
  }

  Result<void> compare_and_delete(std::string_view, std::string_view, std::string_view) override {
    ADD_FAILURE();
    return {};
  }

  Result<void> remove_object(std::string_view) override {
    ADD_FAILURE();
    return {};
  }
};

TEST(CounterSum, UsesOneBatchAndRestoresIngressOrder) {
  ReverseReads store;
  store.responses = {std::nullopt, "5", "7"};
  auto snap = take_snapshot(store, kIds, job());
  ASSERT_TRUE(snap);
  EXPECT_EQ(store.pending, 0U);
  EXPECT_EQ(snap->total, 12);
  ASSERT_EQ(snap->items.size(), 3U);
  for (std::size_t i = 0; i < 3; ++i) {
    EXPECT_EQ(snap->items[i].ingress_id, kIds[i]);
    EXPECT_EQ(snap->items[i].raw, *store.responses[i]);
  }
}

TEST(CounterSum, FirstIngressProblemWinsDespiteReverseCompletion) {
  ReverseReads store;
  auto check = [&](SnapshotProblem problem, const std::string& oid) {
    auto snap = take_snapshot(store, kIds, job());
    ASSERT_FALSE(snap);
    EXPECT_EQ(snap.error().problem, problem);
    EXPECT_EQ(snap.error().oid, oid);
    EXPECT_EQ(store.pending, 0U);
  };
  store.responses = {"1", fail(ErrorKind::kTransient, "second"),
                     fail(ErrorKind::kPermanent, "last")};
  check(SnapshotProblem::Store, "t.b.2.4.5");
  store.responses[0] = "00";
  check(SnapshotProblem::Invalid, "t.b.2.9.5");
  store.responses[0] = fail(ErrorKind::kTransient, "first");
  store.responses[1] = "00";
  check(SnapshotProblem::Store, "t.b.2.9.5");
  store.responses[0] = "9223372036854775807";
  store.responses[1] = "1";
  check(SnapshotProblem::Overflow, "t.b.2.4.5");
}
}  // namespace
}  // namespace tiering::agent
