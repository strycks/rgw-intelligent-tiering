// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/transition.h"

#include <gtest/gtest.h>

#include <chrono>
#include <stop_token>
#include <string>
#include <vector>

#include "tiering/clock.h"
#include "tiering/error.h"
#include "tiering/fake_pools.h"
#include "worker_env.h"

namespace tiering::agent::test {
namespace {
void moving(Env& e) {
  e.seed({5, 2, 98, 100, 4, false, {}});
  e.count(4);
}

TEST(Transition, DecaysOnlyNewOrRevivedObjects) {
  struct Row {
    int day;
    double score;
    int next;
    int generation;
  };

  for (auto row : {Row{99, 0.5, 102, 2}, Row{98, 0.25, 101, 2}, Row{97, 0.125, -1, 2},
                   Row{-1, 0.5, 102, 2}, Row{97, 0.125, -1, 5}, Row{95, 0.53125, 102, 6}}) {
    Env e;
    e.j.day = row.day;
    e.count(1);
    if (row.generation == 5) {
      e.dead(10);
      e.count(11);
    }
    if (row.generation == 6) {
      e.seed({4, 2, 94, 95, 0, false, {}});
    }
    auto l = e.run();
    EXPECT_EQ(l.path, "transition");
    EXPECT_EQ(l.result, "committed");
    EXPECT_EQ(l.target, row.next < 0 ? "GLACIER" : "COLD");
    EXPECT_EQ(l.score_after, row.score);
    EXPECT_EQ(l.revived, row.generation == 5);
    EXPECT_EQ(l.k, row.generation == 6 ? 6 : 1);
    EXPECT_EQ(l.gen_after, row.generation);
    EXPECT_EQ(e.current().next_eval_day, row.next);
    EXPECT_EQ(e.current().score, row.score);
    EXPECT_EQ(l.entry_deleted, row.day >= 0);
  }
}

TEST(Transition, CommitsOrDefersByOutcome) {
  for (auto out : {Out::kCompleted, Out::kAlreadyInTarget, Out::kStale, Out::kNotFound, Out::kBusy,
                   Out::kUnknown, Out::kUnsupported, Out::kInvalidRequest, Out::kInternalError}) {
    Env e;
    moving(e);
    std::vector<std::string> order;
    e.hooks.after_claim = [&] {
      order.emplace_back("claim");
      e.cache.put(e.j.inflight_key(), 9620000, 6020000);
    };
    e.hooks.after_commit = [&] { order.emplace_back("commit"); };
    e.schedule.set_hook(FakeOp::Insert, [&](auto, const auto&) {
      order.emplace_back("insert");
      return FakeAction::Proceed;
    });
    e.schedule.set_hook(FakeOp::RemoveKey, [&](auto, const auto&) {
      order.emplace_back("remove");
      return FakeAction::Proceed;
    });
    e.client.move = [&](const TransitionRequest& req) {
      order.emplace_back("rpc");
      auto st = e.current();
      EXPECT_EQ(st.generation, 6U);
      EXPECT_EQ(Env::claim(st).job_id, req.job_id);
      EXPECT_EQ(req.target_storage_class, "COLD");
      EXPECT_EQ(req.expected_mtime_ns, 42U);
      EXPECT_EQ(req.object.storage_key, e.j.key);
      EXPECT_EQ(req.bucket_name, "mybucket");
      return TransitionResponse{out, 0, {}, 0, req.job_id, {}};
    };
    auto l = e.run();
    bool deferred = out == Out::kBusy || out == Out::kUnknown;
    EXPECT_EQ(l.result, deferred ? "deferred" : "committed");
    EXPECT_EQ(e.client.moves, out == Out::kBusy ? 3 : 1);
    EXPECT_EQ(e.state.calls(FakeOp::Swap), deferred ? 1U : 2U);
    EXPECT_EQ(e.has(99), deferred);
    auto st = e.current();
    EXPECT_EQ(st.pending.has_value(), deferred);
    EXPECT_EQ(st.last_cnt, 4);
    EXPECT_EQ(st.deleted, out == Out::kNotFound);
    if (deferred) {
      EXPECT_EQ(e.cache.get(e.j.inflight_key(), 6020000), 9620000U);
      EXPECT_FALSE(l.lease_requeued);
      EXPECT_EQ(Env::claim(st).lease_until_unix_ms, 9620000U);
    } else {
      EXPECT_EQ(order, (std::vector<std::string>{"claim", "rpc", "commit", "insert", "remove"}));
      EXPECT_FALSE(e.cache.get(e.j.inflight_key(), 6020000));
      EXPECT_EQ(st.next_eval_day,
                out == Out::kCompleted || out == Out::kAlreadyInTarget ? 102 : 101);
      EXPECT_TRUE(e.has(static_cast<int>(st.next_eval_day)));
    }
    if (out == Out::kUnsupported) {
      EXPECT_EQ(e.metrics.outcome_unsupported, 1U);
    }
  }
}

TEST(Transition, ResumesExpiredClaimsWithoutRescoring) {
  for (const std::string mode : {"already", "renew", "removed", "missing"}) {
    for (bool hint : {false, true}) {
      Env e;
      e.shared.ingress_ids = {1, 2};
      e.pending(1, mode == "removed" ? "OLD" : "COLD");
      e.count(hint ? 8 : 4);
      if (mode == "already") {
        e.client.object.storage_class = "COLD";
      }
      e.client.move = [&](const auto& req) {
        EXPECT_NE(req.job_id, "0123456789abcdef");
        return TransitionResponse{
            mode == "missing" ? Out::kNotFound : Out::kCompleted, 0, {}, 0, req.job_id, {}};
      };
      auto l = e.run();
      bool sent = mode == "renew" || mode == "missing";
      EXPECT_EQ(l.path, mode == "missing" ? "tombstone" : "resume");
      EXPECT_EQ(e.client.moves, sent ? 1 : 0);
      EXPECT_EQ(e.state.calls(FakeOp::Swap), sent ? 2U : 1U);
      EXPECT_EQ(e.counters.calls(FakeOp::Read), 2U);
      EXPECT_EQ(e.client.discoveries, 1);
      EXPECT_EQ(l.hint_moved, hint && mode != "missing");
      EXPECT_EQ(e.has(100), l.hint_moved);
      auto st = e.current();
      EXPECT_FALSE(st.pending);
      EXPECT_EQ(st.score, mode == "missing" ? 0 : 0.5);
      EXPECT_EQ(st.last_cnt, mode == "missing" && hint ? 8 : 4);
      EXPECT_EQ(st.next_eval_day, mode == "removed" || mode == "missing" ? 101 : 102);
      if (mode == "removed") {
        EXPECT_EQ(l.transition_outcome, "INVALID_REQUEST");
        EXPECT_EQ(l.level, "error");
      }
      if (mode == "already") {
        EXPECT_EQ(l.transition_outcome, "ALREADY_IN_TARGET");
      }
    }
  }
}

TEST(Transition, HintFailureKeepsOldEntryAfterResume) {
  for (bool already : {false, true}) {
    Env e;
    e.pending();
    e.count(8);
    if (already) {
      e.client.object.storage_class = "COLD";
    }
    e.schedule.set_hook(FakeOp::Insert, [](auto, const FakeCall& call) -> Result<FakeAction> {
      if (call.oid == "100..b1.0.0") {
        return fail(ErrorKind::kTransient, "offline");
      }
      return FakeAction::Proceed;
    });
    auto l = e.run();
    EXPECT_EQ(l.drop_reason, "schedule_insert");
    EXPECT_FALSE(l.hint_moved);
    EXPECT_TRUE(e.has(99));
    EXPECT_TRUE(e.has(102));
  }
}

TEST(Transition, ClaimAndCommitConflictsHaveDifferentReadback) {
  for (int at : {1, 2}) {
    Env e;
    moving(e);
    e.state.set_hook(FakeOp::Swap, [&](auto n, const auto&) {
      if (static_cast<int>(n) == at) {
        e.pending(9999999);
      }
      return FakeAction::Proceed;
    });
    EXPECT_EQ(e.run().result, "conflict");
    EXPECT_EQ(e.state.calls(FakeOp::Read), at == 1 ? 2U : 1U);
    EXPECT_TRUE(e.has(99));
    EXPECT_EQ(e.client.moves, at - 1);
  }
}

TEST(Transition, RechecksDayAfterDiscovery) {
  for (bool resume : {true, false}) {
    for (bool negative : {true, false}) {
      Env e;
      moving(e);
      if (resume) {
        e.pending();
      }
      auto before = e.raw();
      e.client.lookup = [&](const auto& req) {
        e.clock.set_wall(negative ? WallTime(-1s) : WallTime(6080s));
        return TransitionResponse{Out::kDiscovered, 0, e.client.object, 0, req.job_id, {}};
      };
      auto l = e.run();
      EXPECT_EQ(l.drop_reason, "transition_day_changed");
      EXPECT_EQ(l.path, resume ? "resume" : "transition");
      EXPECT_EQ(e.raw(), before);
      EXPECT_TRUE(e.has(99));
      EXPECT_EQ(e.client.moves, 0);
      EXPECT_EQ(e.state.calls(FakeOp::Swap), 0U);
    }
  }
}

TEST(Transition, StartsLeaseAfterDiscoveryAndChecksClosureAtRemoval) {
  Env e;
  moving(e);
  e.clock.set_wall(WallTime(6001s));
  e.client.lookup = [&](const auto& req) {
    e.clock.advance(7s);
    return TransitionResponse{Out::kDiscovered, 0, e.client.object, 0, req.job_id, {}};
  };
  e.client.move = [&](const auto& req) {
    EXPECT_EQ(Env::claim(e.current()).lease_until_unix_ms, 9608000U);
    e.clock.advance(2s);
    return TransitionResponse{Out::kCompleted, 0, {}, 0, req.job_id, {}};
  };
  auto l = e.run();
  EXPECT_TRUE(l.entry_deleted);
  EXPECT_EQ(l.duration_ms, 9000);
  EXPECT_EQ(e.metrics.jobs_done, 1U);
}

TEST(Transition, RequiresStrictRetryBudget) {
  for (int delta : {1000, 21, 10}) {
    Env e;
    moving(e);
    e.cfg.lease_ms = 20000;
    e.cfg.transition_rpc_timeout_ms = 15000;
    e.cfg.retry_base_ms = 20;
    e.cfg.retry_max_ms = 20;
    e.client.move = [&](const auto& req) {
      e.clock.advance(std::chrono::milliseconds(5000 - delta));
      return TransitionResponse{
          e.client.moves == 1 ? Out::kRetryable : Out::kCompleted, 0, {}, 0, req.job_id, {}};
    };
    auto l = e.run();
    EXPECT_EQ(e.client.moves, delta == 10 ? 1 : 2);
    EXPECT_EQ(l.result, delta == 10 ? "deferred" : "committed");
    EXPECT_EQ(e.state.calls(FakeOp::Swap), delta == 10 ? 1U : 2U);
  }
}

TEST(Transition, CancellationInterruptsBusyBackoff) {
  Env e;
  moving(e);
  e.cfg.retry_base_ms = 5000;
  std::stop_source source;
  e.client.move = [&](const auto& req) {
    source.request_stop();
    return TransitionResponse{Out::kBusy, 0, {}, 0, req.job_id, {}};
  };
  auto l = e.run(source.get_token());
  EXPECT_EQ(l.result, "deferred");
  EXPECT_EQ(l.transition_outcome, "BUSY");
  EXPECT_EQ(l.duration_ms, 0);
  EXPECT_EQ(e.client.moves, 1);
}

TEST(Transition, OnlyExplicitRefusalsShortenLease) {
  for (auto out :
       {Out::kOverloaded, Out::kShuttingDown, Out::kRetryable, Out::kBusy, Out::kUnknown}) {
    Env e;
    moving(e);
    e.cfg.transition_max_attempts = 2;
    std::vector<TransitionRequest> requests;
    e.client.move = [&](const auto& req) {
      requests.push_back(req);
      return TransitionResponse{out, 0, {}, 0, req.job_id, {}};
    };
    auto l = e.run();
    bool shortened = out != Out::kBusy && out != Out::kUnknown;
    EXPECT_EQ(l.lease_requeued, shortened);
    EXPECT_EQ(e.metrics.transition_requeued, shortened ? 1U : 0U);
    ASSERT_EQ(requests.size(), out == Out::kUnknown ? 1U : 2U);
    EXPECT_EQ(requests.front(), requests.back());
    auto st = e.current();
    EXPECT_EQ(st.generation, shortened ? 7U : 6U);
    auto expected = shortened ? 6080100U : 9620000U;
    EXPECT_EQ(Env::claim(st).lease_until_unix_ms, expected);
    EXPECT_EQ(e.cache.get(e.j.inflight_key(), 6020000), expected);
    EXPECT_TRUE(e.has(99));
    EXPECT_EQ(l.result, "deferred");
  }
}

TEST(Transition, NeverExtendsLease) {
  Env e;
  moving(e);
  e.cfg.transition_max_attempts = 1;
  e.client.move = [&](const auto& req) {
    e.clock.advance(3550s);
    return TransitionResponse{Out::kRetryable, 0, {}, 0, req.job_id, {}};
  };
  EXPECT_FALSE(e.run().lease_requeued);
  EXPECT_EQ(Env::claim(e.current()).lease_until_unix_ms, 9620000U);
  EXPECT_EQ(e.state.calls(FakeOp::Swap), 1U);
}

TEST(Transition, ResolvesRequeueConflictAndUnknown) {
  for (const std::string mode : {"conflict", "applied", "unchanged"}) {
    Env e;
    moving(e);
    e.cfg.transition_max_attempts = 1;
    e.client.move = [](const auto& req) {
      return TransitionResponse{Out::kRetryable, 0, {}, 0, req.job_id, {}};
    };
    e.state.set_hook(FakeOp::Swap, [&](auto n, const auto&) -> Result<FakeAction> {
      if (n == 1) {
        return FakeAction::Proceed;
      }
      if (mode == "applied") {
        return FakeAction::LoseReply;
      }
      return fail(mode == "conflict" ? ErrorKind::kConflict : ErrorKind::kUnknownOutcome, "fault");
    });
    auto l = e.run();
    EXPECT_EQ(l.result, mode == "conflict"  ? "conflict"
                        : mode == "applied" ? "deferred"
                                            : "dropped");
    EXPECT_EQ(l.lease_requeued, mode == "applied");
    EXPECT_TRUE(e.has(99));
    EXPECT_EQ(e.cache.get(e.j.inflight_key(), 6020000).has_value(), mode == "applied");
    if (mode == "unchanged") {
      EXPECT_EQ(l.drop_reason, "cas_unknown_not_applied");
    }
  }
}

TEST(Transition, RejectsWrongIdsAndAcceptsEmptyOnlyForRefusal) {
  for (auto out : {Out::kOverloaded, Out::kShuttingDown, Out::kCompleted}) {
    for (bool empty : {false, true}) {
      Env e;
      moving(e);
      e.client.move = [&](const auto& req) {
        if (e.client.moves == 1) {
          return TransitionResponse{out, 0, {}, 0, empty ? "" : "wrong", {}};
        }
        return TransitionResponse{Out::kCompleted, 0, {}, 0, req.job_id, {}};
      };
      auto l = e.run();
      bool retry = empty && out != Out::kCompleted;
      EXPECT_EQ(l.transition_outcome, retry ? "COMPLETED" : "UNKNOWN");
      EXPECT_EQ(e.client.moves, retry ? 2 : 1);
      EXPECT_EQ(e.current().pending.has_value(), !retry);
      EXPECT_FALSE(l.lease_requeued);
    }
  }
}

TEST(Transition, RecordsBreakerPerAttemptAndResetsOnCompletion) {
  for (const std::string mode : {"overloaded", "error", "reset"}) {
    Env e;
    moving(e);
    e.client.move = [&](const auto& req) -> Result<TransitionResponse> {
      if (mode == "error") {
        return fail(ErrorKind::kUnknownOutcome, "lost");
      }
      return TransitionResponse{
          mode == "reset" && e.client.moves == 3 ? Out::kCompleted : Out::kOverloaded,
          0,
          {},
          0,
          req.job_id,
          {}};
    };
    e.run();
    EXPECT_EQ(e.client.moves, mode == "error" ? 1 : 3);
    EXPECT_EQ(e.breaker.is_open(), mode == "overloaded");
    if (mode != "overloaded") {
      e.breaker.record_failure();
      EXPECT_FALSE(e.breaker.is_open());
      e.breaker.record_failure();
      EXPECT_EQ(e.breaker.is_open(), mode == "error");
    }
  }
}
}  // namespace
}  // namespace tiering::agent::test
