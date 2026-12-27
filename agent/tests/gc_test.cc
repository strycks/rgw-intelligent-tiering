// SPDX-License-Identifier: LGPL-2.1-or-later
#include <gtest/gtest.h>

#include <cstddef>
#include <string>
#include <vector>

#include "tiering/error.h"
#include "tiering/fake_pools.h"
#include "tiering/tiering_state.h"
#include "worker_env.h"

namespace tiering::agent::test {
TEST(GarbageCollection, RepairsTombstoneAfterInsertFailure) {
  Env e;
  e.seed({1, 1, 98, 99, 4, false, {}});
  e.count(4);
  e.client.answer(Out::kNotFound, -2);
  e.schedule.set_hook(FakeOp::Insert, failure(ErrorKind::kTransient));
  auto l = e.run();
  EXPECT_EQ(l.drop_reason, "schedule_insert");
  EXPECT_TRUE(e.has(99));
  EXPECT_EQ(e.current(), (TieringState{2, 0, 100, 101, 4, true, {}}));
  e.schedule.set_hook(FakeOp::Insert, {});
  EXPECT_EQ(e.run().path, "gc_wait");
  EXPECT_TRUE(e.has(101));
  EXPECT_FALSE(e.has(99));
  EXPECT_EQ(e.client.discoveries, 1);
}

TEST(GarbageCollection, WaitsWhenEarlyOrManual) {
  for (bool manual : {true, false}) {
    Env e;
    e.dead(4, manual ? 99 : 102);
    e.count(4);
    if (manual) {
      e.j.day = -1;
    }
    auto l = e.run();
    EXPECT_EQ(l.path, "gc_wait");
    EXPECT_EQ(l.entry_deleted, !manual);
    EXPECT_TRUE(e.has(manual ? 99 : 102));
    EXPECT_EQ(e.counters.calls(FakeOp::Delete), 0U);
    EXPECT_EQ(e.state.calls(FakeOp::Delete), 0U);
    EXPECT_EQ(e.client.discoveries, 0);
  }
}

TEST(GarbageCollection, DeletesExactSnapshotBeforeState) {
  for (int n : {1, 2, 3}) {
    Env e;
    e.shared.ingress_ids = {1, 2, 3};
    e.dead(6);
    for (int i = 1; i <= n; ++i) {
      e.count(6 / n, i);
    }
    int deleted = 0;
    e.counters.set_hook(FakeOp::Delete, [&](auto, const FakeCall& c) {
      EXPECT_EQ(c.expected, std::to_string(6 / n));
      EXPECT_EQ(c.key, "key");
      ++deleted;
      return FakeAction::Proceed;
    });
    bool hook = false;
    e.hooks.after_counters = [&](const auto& key) {
      EXPECT_EQ(key, "key");
      EXPECT_EQ(deleted, n);
      hook = true;
    };
    e.state.set_hook(FakeOp::Delete, [&](auto, const auto&) {
      EXPECT_TRUE(hook);
      EXPECT_EQ(deleted, n);
      return FakeAction::Proceed;
    });
    auto l = e.run();
    EXPECT_EQ(l.counters_deleted, n);
    EXPECT_TRUE(l.state_deleted);
    EXPECT_TRUE(l.entry_deleted);
    EXPECT_EQ(e.metrics.gc_counter_deleted.load(), static_cast<unsigned>(n));
    EXPECT_EQ(e.metrics.gc_state_deleted, 1U);
    EXPECT_FALSE(e.raw());
    EXPECT_EQ(e.client.discoveries, 0);
  }
}

TEST(GarbageCollection, FirstIngressFailureWinsAndLaterDeletesStillCount) {
  for (bool unknown_first : {false, true}) {
    Env e;
    e.shared.ingress_ids = {3, 1, 2};
    e.dead(6);
    for (int i : {1, 2, 3}) {
      e.count(2, i);
    }
    e.counters.set_hook(FakeOp::Delete,
                        [&](std::size_t n, const FakeCall& c) -> Result<FakeAction> {
                          if (n == 3) {
                            return FakeAction::Proceed;
                          }
                          if ((n == 1) == unknown_first) {
                            return fail(ErrorKind::kUnknownOutcome, "lost");
                          }
                          e.pools.set(FakePool::Counter, std::string(c.oid), "key", "11");
                          return FakeAction::Proceed;
                        });
    auto l = e.run();
    EXPECT_EQ(l.result, unknown_first ? "dropped" : "conflict");
    EXPECT_EQ(l.drop_reason, unknown_first ? "gc_counter_unknown" : "");
    EXPECT_EQ(l.counters_deleted, 1);
    EXPECT_EQ(e.counters.calls(FakeOp::Delete), 3U);
    EXPECT_EQ(e.metrics.gc_counter_deleted, 0U);
    EXPECT_EQ(e.metrics.gc_counter_conflict, unknown_first ? 0U : 1U);
    EXPECT_TRUE(e.raw());
    EXPECT_TRUE(e.has(99));
  }
}

TEST(GarbageCollection, ConcurrentChangeKeepsStateUnlessCounterIsGone) {
  for (int n : {1, 2, 3}) {
    for (bool removed : {false, true}) {
      Env e;
      e.shared.ingress_ids.clear();
      e.dead(n);
      for (int i = 1; i <= n; ++i) {
        e.shared.ingress_ids.push_back(i);
        e.count(1, i);
      }
      e.counters.set_hook(FakeOp::Delete, [&](auto, const FakeCall& c) {
        if (c.oid == (n == 1 ? ".b1.0.1.0" : ".b1.0.2.0")) {
          if (removed) {
            EXPECT_TRUE(e.pools.counter()->compare_and_delete(c.oid, c.key, c.expected));
          } else {
            e.pools.set(FakePool::Counter, std::string(c.oid), "key", "11");
          }
        }
        return FakeAction::Proceed;
      });
      auto l = e.run();
      EXPECT_EQ(l.counters_deleted, n - 1);
      EXPECT_EQ(l.state_deleted, removed);
      EXPECT_EQ(l.result, removed ? "committed" : "conflict");
      EXPECT_EQ(e.has(99), !removed);
      EXPECT_EQ(e.metrics.gc_counter_deleted.load(), removed ? static_cast<unsigned>(n - 1) : 0U);
    }
  }
}

TEST(GarbageCollection, ResolvesLostStateAndCounterDeletes) {
  for (bool state : {true, false}) {
    for (bool applied : {true, false}) {
      Env e;
      e.dead();
      e.count(4);
      auto& faults = state ? e.state : e.counters;
      if (applied) {
        faults.set_hook(FakeOp::Delete, lose);
      } else {
        faults.set_hook(FakeOp::Delete, failure(ErrorKind::kUnknownOutcome));
      }
      auto l = e.run();
      EXPECT_EQ(l.state_deleted, applied);
      EXPECT_EQ(l.counters_deleted, state || applied ? 1 : 0);
      EXPECT_EQ(l.drop_reason, applied ? ""
                               : state ? "cas_unknown_not_applied"
                                       : "gc_counter_unknown");
      EXPECT_EQ(e.has(99), !applied);
    }
  }
  Env e;
  e.dead();
  e.count(4);
  e.counters.set_hook(FakeOp::Delete, failure(ErrorKind::kPermanent));
  EXPECT_EQ(e.run().drop_reason, "rados_permanent");
  EXPECT_EQ(e.metrics.rados_permanent, 1U);
  EXPECT_TRUE(e.raw());
}

TEST(GarbageCollection, RecoversAfterStateDeleteFails) {
  for (int n : {1, 2}) {
    Env e;
    e.dead();
    e.shared.ingress_ids = {1, 2};
    e.count(4 / n);
    if (n == 2) {
      e.count(2, 2);
    }
    e.state.set_hook(FakeOp::Delete, failure(ErrorKind::kTransient));
    auto l = e.run();
    EXPECT_EQ(l.drop_reason, "state_write");
    EXPECT_EQ(l.counters_deleted, n);
    EXPECT_EQ(e.metrics.gc_counter_deleted, 0U);
    e.state.set_hook(FakeOp::Delete, {});
    e.client.answer(Out::kNotFound, -2);
    EXPECT_TRUE(e.run().state_deleted);
    EXPECT_EQ(e.client.discoveries, 1);
    EXPECT_FALSE(e.has(99));
  }
}

TEST(GarbageCollection, RepairsScheduleForRevivedWinner) {
  Env e;
  e.dead();
  e.count(4);
  e.state.set_hook(FakeOp::Delete, [&](auto, const auto&) {
    e.seed({4, 2, 100, 103, 4, false, {}});
    return FakeAction::Proceed;
  });
  auto l = e.run();
  EXPECT_EQ(l.result, "conflict");
  EXPECT_TRUE(e.has(103));
  EXPECT_FALSE(e.has(99));
  EXPECT_FALSE(e.current().deleted);
}

TEST(GarbageCollection, DiscoversResetOrGrowingCounters) {
  for (int n : {3, 12}) {
    Env e;
    e.dead(10, n == 3 ? 99 : 105);
    e.count(n);
    if (n == 3) {
      e.client.object.storage_class = "GLACIER";
    }
    auto l = e.run();
    EXPECT_TRUE(l.revived);
    EXPECT_EQ(l.delta, n == 3 ? 0 : 2);
    EXPECT_EQ(l.score_after, n == 3 ? 0 : 1);
    EXPECT_FALSE(e.current().deleted);
    EXPECT_EQ(e.current().last_cnt, n);
  }
  Env e;
  e.dead(10, 105);
  e.count(12);
  e.client.answer(Out::kNotFound, -2);
  EXPECT_EQ(e.run().path, "tombstone");
  EXPECT_EQ(e.current().last_cnt, 12);
  EXPECT_TRUE(e.has(101));
}

TEST(GarbageCollection, SkipsDeletedAndPurgedDataEvenOnManualJobs) {
  for (const std::string status : {"DELETED", "PURGED"}) {
    for (int day : {99, -1}) {
      Env e;
      e.j.day = day;
      e.pools.set(FakePool::Control, ".b1", "reshard_status", status);
      e.pools.set(FakePool::Control, ".b1", "deleted_day", "98");
      auto l = e.run();
      EXPECT_EQ(l.path, "bucket_deleted");
      EXPECT_EQ(l.entry_deleted, day >= 0);
      EXPECT_EQ(e.state.calls(FakeOp::Read), 0U);
      EXPECT_EQ(e.counters.calls(FakeOp::Read), 0U);
      EXPECT_EQ(e.client.discoveries, 0);
    }
  }
}

TEST(GarbageCollection, MarksMissingBucketOnEvaluationResumeAndReset) {
  for (int mode : {0, 1, 2}) {
    Env e;
    e.count(3);
    if (mode == 0) {
      e.seed({1, 1, 98, 99, 4, false, {}});
    }
    if (mode == 1) {
      e.pending();
    }
    if (mode == 2) {
      e.dead();
    }
    auto before = e.raw();
    e.client.answer(Out::kNotFound, -2002);
    auto l = e.run();
    EXPECT_EQ(l.path, "bucket_deleted");
    EXPECT_TRUE(l.entry_deleted);
    EXPECT_EQ(e.raw(), before);
    EXPECT_EQ(e.metrics.bucket_marked_deleted, 1U);
    EXPECT_EQ(e.counters.calls(FakeOp::Delete), 0U);
    EXPECT_EQ(e.pools.control()->read(e.j.bucket).value().reshard_status, "DELETED");
  }
}

TEST(GarbageCollection, VerifiesConflictAndUnknownBucketMarks) {
  for (auto kind : {ErrorKind::kConflict, ErrorKind::kUnknownOutcome, ErrorKind::kNotFound}) {
    for (bool applied : {true, false}) {
      if (kind == ErrorKind::kNotFound && applied) {
        continue;
      }
      Env e;
      e.count(4);
      e.client.answer(Out::kNotFound, -2002);
      e.control.set_hook(FakeOp::MarkDeleted, [&](auto, const auto&) -> Result<FakeAction> {
        if (applied) {
          EXPECT_TRUE(e.pools.control()->mark_deleted(e.j.bucket, 100));
        } else if (kind == ErrorKind::kConflict) {
          e.pools.set(FakePool::Control, ".b1", "reshard_status", "RESHARDING");
        }
        return fail(kind, "fault");
      });
      auto l = e.run();
      EXPECT_EQ(l.entry_deleted, applied);
      EXPECT_EQ(l.drop_reason, applied                        ? ""
                               : kind == ErrorKind::kConflict ? "bucket_mark_conflict"
                               : kind == ErrorKind::kNotFound ? "control_missing"
                                                              : "bucket_mark_unknown");
    }
  }
}
}  // namespace tiering::agent::test
