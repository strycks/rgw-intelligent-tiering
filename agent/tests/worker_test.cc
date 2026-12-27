// SPDX-License-Identifier: LGPL-2.1-or-later
#include <gtest/gtest.h>

#include <chrono>
#include <fstream>
#include <string>
#include <vector>

#include "tiering/agent/metrics.h"
#include "tiering/clock.h"
#include "tiering/error.h"
#include "tiering/fake_pools.h"
#include "tiering/tiering_state.h"
#include "tiering/transition.h"
#include "worker_env.h"

namespace tiering::agent::test {
TEST(Worker, MatchesGoJobLines) {
  std::ifstream input(AGENT_FIXTURES "/jobs.jsonl");
  for (const std::string path :
       {"dropped", "no_data", "bucket_deleted", "recalc", "k0", "tombstone", "gc_wait", "gc",
        "defer_pending", "transition", "resume"}) {
    SCOPED_TRACE(path);
    Env e;
    if (path == "resume") {
      e.pending();
    }
    if (path != "no_data") {
      e.count(path == "transition" ? 1 : 4);
    }
    if (path == "dropped") {
      e.j.shard_version = 1;
    }
    if (path == "bucket_deleted") {
      e.client.answer(Out::kNotFound, -2002);
    }
    if (path == "tombstone") {
      e.client.answer(Out::kNotFound, -2);
    }
    if (path == "gc_wait") {
      e.dead(4, 102);
    }
    if (path == "gc") {
      e.dead();
    }
    if (path == "k0") {
      e.seed({3, 2, 100, 103, 4, false, {}});
    }
    if (path == "defer_pending") {
      e.pending(7020000);
    }
    std::string line;
    ASSERT_TRUE(std::getline(input, line));
    auto l = e.run();
    EXPECT_EQ(l.path, path);
    EXPECT_EQ(l.line(e.clock.now()).value(), line + "\n");
    EXPECT_EQ(e.logs.size(), 1U);
  }
  EXPECT_TRUE(input.peek() == std::ifstream::traits_type::eof());
}

TEST(Worker, ReadsStateThenCountersAndPublishesBeforeRemoval) {
  Env e;
  e.shared.ingress_ids = {1, 2, 3};
  e.count(1);
  e.count(1, 2);
  e.count(2, 3);
  std::vector<std::string> order;
  auto trace = [&](const std::string& label) {
    return [&, label](auto, const FakeCall& c) {
      order.push_back(label + std::string(c.oid));
      return FakeAction::Proceed;
    };
  };
  e.state.set_hook(FakeOp::Read, trace("read"));
  e.counters.set_hook(FakeOp::Read, trace("read"));
  e.state.set_hook(FakeOp::Swap, trace("swap"));
  e.schedule.set_hook(FakeOp::Insert, trace("insert"));
  e.schedule.set_hook(FakeOp::RemoveKey, trace("delete"));
  e.hooks.after_commit = [&] { order.emplace_back("commit"); };
  e.client.lookup = [&](const auto& req) {
    order.emplace_back("discover");
    return TransitionResponse{Out::kDiscovered, 0, e.client.object, 0, req.job_id, {}};
  };
  auto l = e.run();
  EXPECT_EQ(l.result, "committed");
  EXPECT_EQ(l.score_after, 2);
  EXPECT_EQ(e.current(), (TieringState{1, 2, 100, 102, 4, false, {}}));
  EXPECT_TRUE(e.has(102));
  EXPECT_FALSE(e.has(99));
  EXPECT_EQ(order, (std::vector<std::string>{"read.b1.0.0", "read.b1.0.1.0", "read.b1.0.2.0",
                                             "read.b1.0.3.0", "discover", "swap.b1.0.0", "commit",
                                             "insert102..b1.0.0", "delete99..b1.0.0"}));
}

TEST(Worker, RepairsSameDayScheduleAndMovesNewAccessHint) {
  for (int n : {4, 6}) {
    Env e;
    e.seed({3, 2, 100, 103, 4, false, {}});
    e.count(n);
    auto l = e.run();
    EXPECT_EQ(l.path, "k0");
    EXPECT_EQ(l.hint_moved, n > 4);
    EXPECT_EQ(e.has(100), n > 4);
    EXPECT_TRUE(e.has(103));
    EXPECT_FALSE(e.has(99));
    EXPECT_EQ(e.state.calls(FakeOp::Swap), 0U);
    EXPECT_EQ(e.client.discoveries, 0);
  }
}

TEST(Worker, SkipsOpenAndManualDeletes) {
  for (auto d : {100, -1}) {
    for (auto n : {0, 4}) {
      Env e;
      e.j.day = d;
      if (n) {
        e.count(n);
      }
      auto l = e.run();
      EXPECT_EQ(l.path, n ? "recalc" : "no_data");
      EXPECT_FALSE(l.entry_deleted);
      EXPECT_EQ(e.schedule.calls(FakeOp::RemoveKey), 0U);
      EXPECT_EQ(e.client.discoveries, n ? 1 : 0);
    }
  }
}

TEST(Worker, DecaysLateFirstEvaluationAndClampsCounterReset) {
  Env e;
  e.j.day = 97;
  e.count(1);
  e.client.object.storage_class = "GLACIER";
  auto l = e.run();
  EXPECT_EQ(l.score_after, 0.125);
  EXPECT_EQ(l.next_eval_day, -1);
  EXPECT_EQ(l.path, "recalc");
  Env reset;
  reset.seed({1, 4, 99, 100, 10, false, {}});
  reset.count(4);
  EXPECT_EQ(reset.run().delta, 0);
  EXPECT_EQ(reset.current().last_cnt, 4);
  Env weird;
  weird.count(4);
  weird.client.object.storage_class = "WEIRD";
  auto blocked = weird.run();
  EXPECT_EQ(blocked.blocked_reason, "unknown_storage_class");
  EXPECT_EQ(blocked.next_eval_day, 101);
}

TEST(Worker, UsesPostCounterTimeAndRejectsRegression) {
  Env e;
  e.seed({1, 4, 100, 101, 4, false, {}});
  e.count(4);
  e.counters.set_hook(FakeOp::Read, [&](auto, const auto&) {
    e.clock.advance(60s);
    return FakeAction::Proceed;
  });
  auto l = e.run();
  EXPECT_EQ(l.today, 101);
  EXPECT_EQ(l.k, 1);
  EXPECT_EQ(l.path, "recalc");
  for (bool negative : {true, false}) {
    Env bad;
    if (negative) {
      bad.clock.set_wall(WallTime(-1ns));
    } else {
      bad.pending(7020000);
      bad.clock.set_wall(WallTime(96 * 60s));
    }
    EXPECT_EQ(bad.run().drop_reason, "clock_regression");
    EXPECT_EQ(bad.client.discoveries, 0);
    EXPECT_EQ(bad.counters.calls(FakeOp::Read), 1U);
    EXPECT_EQ(bad.state.calls(FakeOp::Swap), 0U);
  }
}

TEST(Worker, ActiveLeaseThenCacheAvoidReadsUntilExpiry) {
  Env e;
  e.shared.ingress_ids = {1, 2};
  e.pending(6020100);
  EXPECT_EQ(e.run().path, "defer_pending");
  EXPECT_EQ(e.run().path, "defer_pending");
  EXPECT_EQ(e.state.calls(FakeOp::Read), 1U);
  EXPECT_EQ(e.counters.calls(FakeOp::Read), 0U);
  EXPECT_EQ(e.metrics.pending_cache_hit, 1U);
  EXPECT_EQ(e.client.discoveries, 0);
  EXPECT_TRUE(e.has(99));
  e.j.key = "other";
  EXPECT_EQ(e.run().path, "no_data");
  e.j.key = "key";
  e.clock.advance(100ms);
  e.client.object.storage_class = "COLD";
  EXPECT_EQ(e.run().path, "resume");
  EXPECT_EQ(e.counters.calls(FakeOp::Read), 4U);
}

TEST(Worker, ConflictRepairsWinnerOnlyAfterSuccessfulInsert) {
  for (auto error : {ErrorKind::kTransient, ErrorKind::kUnknownOutcome, ErrorKind::kConflict}) {
    Env e;
    e.count(4);
    e.state.set_hook(FakeOp::Swap, [&](auto, const auto&) {
      e.seed({2, 2, 100, 104, 4, false, {}});
      return FakeAction::Proceed;
    });
    bool ok = error == ErrorKind::kConflict;
    if (!ok) {
      e.schedule.set_hook(FakeOp::Insert, failure(error));
    }
    auto l = e.run();
    EXPECT_EQ(l.result, ok ? "conflict" : "dropped");
    EXPECT_EQ(l.drop_reason, ok ? "" : "schedule_insert");
    EXPECT_EQ(e.has(99), !ok);
    EXPECT_EQ(e.has(104), ok);
    EXPECT_EQ(e.schedule.calls(FakeOp::RemoveKey), ok ? 1U : 0U);
  }
}

TEST(Worker, ResolvesLostCasByComparingExactBytes) {
  for (bool applied : {true, false}) {
    Env e;
    e.count(4);
    if (applied) {
      e.state.set_hook(FakeOp::Swap, lose);
    } else {
      e.state.set_hook(FakeOp::Swap, failure(ErrorKind::kUnknownOutcome));
    }
    auto l = e.run();
    EXPECT_EQ(l.result, applied ? "committed" : "dropped");
    EXPECT_EQ(l.drop_reason, applied ? "" : "cas_unknown_not_applied");
    EXPECT_EQ(e.has(99), !applied);
    EXPECT_EQ(e.has(102), applied);
  }
}

TEST(Worker, RejectsStaleRoutesBeforeState) {
  for (const std::string reason : {"control_missing", "control_resharding", "stale_shard_version",
                                   "bad_shard", "shard_mismatch"}) {
    Env e;
    if (reason == "control_missing") {
      e.control.set_hook(FakeOp::Read, failure(ErrorKind::kNotFound));
    }
    if (reason == "control_resharding") {
      e.pools.set(FakePool::Control, ".b1", "reshard_status", "RESHARDING");
    }
    if (reason == "stale_shard_version") {
      ++e.j.shard_version;
    }
    if (reason == "bad_shard") {
      ++e.j.shard;
    }
    if (reason == "shard_mismatch") {
      e.pools.set(FakePool::Control, ".b1", "num_shards", "2");
      e.j.shard = 1;
    }
    EXPECT_EQ(e.run().drop_reason, reason);
    EXPECT_EQ(e.state.calls(FakeOp::Read), 0U);
  }
}

TEST(Worker, PermanentFailureAndCorruptionSetHoldoffBeforeLog) {
  for (bool corrupt : {true, false}) {
    Env e;
    if (corrupt) {
      e.pools.set(FakePool::State, ".b1.0.0", "key", "bad");
    } else {
      e.state.set_hook(FakeOp::Read, failure(ErrorKind::kPermanent));
    }
    e.shared.emit = [&](const JobLog&) {
      EXPECT_TRUE(e.holdoff.blocked(e.j.inflight_key()));
      EXPECT_EQ(e.inflight.size(), 0U);
    };
    auto l = e.run();
    EXPECT_EQ(l.drop_reason, corrupt ? "state_corrupt" : "rados_permanent");
    EXPECT_EQ(l.level, corrupt ? "warn" : "error");
    EXPECT_EQ(e.metrics.rados_permanent, corrupt ? 0U : 1U);
    e.state.set_hook(FakeOp::Read, {});
    e.seed({1, 1, 100, 101, 4, false, {}});
    e.shared.emit = [&](const JobLog&) { EXPECT_FALSE(e.holdoff.blocked(e.j.inflight_key())); };
    EXPECT_EQ(e.run().result, "committed");
  }
}

TEST(Worker, BreakerStopsBeforeControlOrDiscover) {
  for (bool early : {true, false}) {
    Env e;
    e.count(4);
    if (early) {
      e.open();
    } else {
      e.state.set_hook(FakeOp::Read, [&](auto, const auto&) {
        e.open();
        return FakeAction::Proceed;
      });
    }
    auto l = e.run();
    EXPECT_EQ(l.drop_reason, "discover_breaker_open");
    EXPECT_EQ(l.level, "warn");
    EXPECT_EQ(e.metrics.breaker_rejected, 1U);
    EXPECT_EQ(e.control.calls(FakeOp::Read), early ? 0U : 1U);
    EXPECT_EQ(e.client.discoveries, 0);
    EXPECT_EQ(e.holdoff.size(), 0U);
  }
}

TEST(Worker, DiscoverErrorsTripOncePerCallAndTruncateUtf8) {
  Env e;
  e.count(4);
  e.client.lookup = [](const auto&) -> Result<TransitionResponse> {
    return fail(ErrorKind::kTransient, std::string(199, 'a') + "€");
  };
  for (int i = 1; i <= 3; ++i) {
    auto l = e.run();
    EXPECT_EQ(l.drop_reason, "discover_rpc");
    EXPECT_EQ(l.drop_detail, std::string(199, 'a'));
    EXPECT_EQ(e.breaker.is_open(), i == 3);
  }
  EXPECT_EQ(e.run().drop_reason, "discover_breaker_open");
  EXPECT_EQ(e.client.discoveries, 3);
}

TEST(Worker, ManualDiscoveryReportsErrorsWithGuardsDisabled) {
  Env e(false);
  e.count(4);
  e.j.day = -1;
  e.client.lookup = [](const auto&) -> Result<TransitionResponse> {
    return fail(ErrorKind::kTransient, "transitiond dial timeout");
  };
  for (int i = 0; i < 4; ++i) {
    auto l = e.run();
    EXPECT_EQ(l.drop_reason, "discover_rpc");
    EXPECT_EQ(l.drop_detail, "transitiond dial timeout");
  }
  EXPECT_EQ(e.holdoff.size(), 0U);
  EXPECT_FALSE(e.breaker.is_open());
  e.client.lookup = {};
  EXPECT_EQ(e.run().result, "committed");
}

TEST(Worker, ClassifiesDiscoverRepliesAndMismatches) {
  for (auto out : {Out::kOverloaded, Out::kShuttingDown, Out::kDiscovered, Out::kNotFound,
                   Out::kBusy, Out::kRetryable}) {
    for (const std::string id : {"match", "", "wrong"}) {
      Env e;
      e.count(4);
      e.breaker.record_failure();
      e.breaker.record_failure();
      e.client.lookup = [&](const auto& req) {
        return TransitionResponse{out, 0, e.client.object, 0, id == "match" ? req.job_id : id, {}};
      };
      auto l = e.run();
      bool busy = out == Out::kOverloaded || out == Out::kShuttingDown;
      bool mismatch = id != "match" && !(id.empty() && busy);
      EXPECT_EQ(l.drop_reason == "discover_rpc", mismatch);
      EXPECT_EQ(e.breaker.is_open(), busy || mismatch);
      if (mismatch) {
        EXPECT_TRUE(l.drop_detail.starts_with("response_mismatch"));
      }
      if (out == Out::kRetryable && !mismatch) {
        EXPECT_EQ(l.drop_reason, "discover_RETRYABLE");
        EXPECT_TRUE(e.has(99));
      }
      if (!busy && !mismatch) {
        e.breaker.record_failure();
        EXPECT_FALSE(e.breaker.is_open());
      }
    }
  }
}
}  // namespace tiering::agent::test
