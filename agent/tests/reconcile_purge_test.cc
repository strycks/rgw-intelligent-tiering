// SPDX-License-Identifier: LGPL-2.1-or-later
#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <stop_token>
#include <string>
#include <vector>

#include "reconcile_env.h"
#include "tiering/clock.h"
#include "tiering/error.h"
#include "tiering/fake_pools.h"

namespace tiering::agent::test {
namespace {
void deleted(ReconcileEnv& e, std::int64_t day = 98) {
  e.active("bk");
  ASSERT_TRUE(e.control->mark_deleted({"", "bk"}, day));
  e.pools.set(FakePool::Schedule, "99..bk.0.3", "key", "1");
  e.count("key", "1", ".bk.0.1.3");
  e.count("key", "2", ".bk.0.9.3");
  e.pools.set(FakePool::State, ".bk.0.3", "key", "value");
  e.pools.set(FakePool::State, ".bk.1.7", "key", "value");
}

TEST(Reconcile, MatchesGoLinesAndDoesNotWriteInDryRun) {
  std::ifstream input(AGENT_FIXTURES "/reconcile.jsonl");
  for (bool dry : {false, true}) {
    ReconcileEnv e;
    deleted(e);
    e.active();
    e.count("k\xffv", "5");
    auto s = e.run(dry);
    EXPECT_EQ(s.hints, 1U);
    EXPECT_EQ(s.errors, 0U);
    EXPECT_EQ(s.counter_pages, 1U);
    EXPECT_EQ(s.state_pages, 1U);
    EXPECT_EQ(s.deleted_buckets, 1U);
    EXPECT_EQ(s.purge_due_buckets, 1U);
    EXPECT_EQ(s.removed_oids, dry ? 0U : 5U);
    EXPECT_EQ(s.purged_buckets, dry ? 0U : 1U);
    EXPECT_EQ(e.schedule->faults.calls(FakeOp::Insert), dry ? 0U : 1U);
    EXPECT_EQ(e.schedule->faults.calls(FakeOp::Remove), dry ? 0U : 1U);
    EXPECT_EQ(e.state->faults.calls(FakeOp::Remove), dry ? 0U : 2U);
    EXPECT_EQ(e.counter->faults.calls(FakeOp::Remove), dry ? 0U : 2U);
    EXPECT_EQ(e.control->faults.calls(FakeOp::MarkPurged), dry ? 0U : 1U);
    EXPECT_EQ(e.control->read({"", "bk"}).value().reshard_status, dry ? "DELETED" : "PURGED");
    std::string expected;
    for (int i = 0; i < 3; ++i) {
      std::string line;
      ASSERT_TRUE(std::getline(input, line));
      expected += line + "\n";
    }
    EXPECT_EQ(e.out.str(), expected);
  }
}

TEST(Reconcile, NeverRepairsDeletedOrPurgedBuckets) {
  for (bool purged : {false, true}) {
    ReconcileEnv e;
    deleted(e, purged ? 1 : 100);
    if (purged) {
      ASSERT_TRUE(e.control->mark_purged({"", "bk"}));
    }
    e.count("unseen", "2", ".bk.0.1.0");
    auto s = e.run();
    EXPECT_EQ(s.deleted_buckets, 1U);
    EXPECT_EQ(s.purge_due_buckets, 0U);
    EXPECT_EQ(s.errors, 0U);
    EXPECT_EQ(s.hints, 0U);
    EXPECT_EQ(s.counter_oids, 0U);
    EXPECT_EQ(s.removed_oids, 0U);
    EXPECT_EQ(s.purged_buckets, 0U);
    EXPECT_EQ(e.control->faults.calls(FakeOp::List), 1U);
    EXPECT_EQ(e.schedule->faults.calls(FakeOp::List), 0U);
    EXPECT_EQ(e.state->faults.calls(FakeOp::List), 0U);
    EXPECT_EQ(e.out.str().find("reconcile_purge"), std::string::npos);
  }
}

TEST(Reconcile, WaitsUntilTheExactDueDay) {
  ReconcileEnv e;
  deleted(e);
  e.config.gc_after_days = 3;
  EXPECT_EQ(e.run().removed_oids, 0U);
  e.clock.advance(std::chrono::seconds(60));
  EXPECT_EQ(e.run().removed_oids, 5U);
  ReconcileEnv overflow;
  deleted(overflow, INT64_MAX);
  auto s = overflow.run();
  EXPECT_EQ(s.errors, 1U);
  EXPECT_EQ(s.purge_due_buckets, 0U);
  EXPECT_EQ(s.removed_oids, 0U);
}

void siblings(ReconcileEnv& e) {
  e.active("bk.7.3");
  e.active("bk.0");
  for (const std::string prefix : {".bk.7.3", ".bk.0", ".bk.other.0.12", "tenant.bk", ".bk2"}) {
    e.pools.set(FakePool::State, prefix + ".0.0", "s", "x");
    e.count("c", "1", prefix + ".0.9.0");
    e.pools.set(FakePool::Schedule, "99." + prefix + ".0.0", "d", "1");
  }
  e.pools.set(FakePool::State, ".bk.01.3", "s", "x");
  e.count("c", "1", ".bk.0.0.0");
  e.pools.set(FakePool::Schedule, "99..bk.0.03", "d", "1");
}

void intact(const ReconcileEnv& e) {
  for (const std::string prefix : {".bk.7.3", ".bk.0", ".bk.other.0.12", "tenant.bk", ".bk2"}) {
    EXPECT_EQ(e.pools.get(FakePool::State, prefix + ".0.0", "s"), "x");
    EXPECT_EQ(e.pools.get(FakePool::Counter, prefix + ".0.9.0", "c"), "1");
    EXPECT_EQ(e.pools.get(FakePool::Schedule, "99." + prefix + ".0.0", "d"), "1");
  }
  EXPECT_EQ(e.pools.get(FakePool::State, ".bk.01.3", "s"), "x");
  EXPECT_EQ(e.pools.get(FakePool::Counter, ".bk.0.0.0", "c"), "1");
  EXPECT_EQ(e.pools.get(FakePool::Schedule, "99..bk.0.03", "d"), "1");
}

TEST(Reconcile, PurgesOnlyCompleteBucketMatches) {
  ReconcileEnv e;
  deleted(e);
  siblings(e);
  EXPECT_EQ(e.run().removed_oids, 5U);
  intact(e);
  EXPECT_EQ(e.control->read({"", "bk.0"}).value().reshard_status, "ACTIVE");
}

TEST(Reconcile, OrdersPurgesByTenantThenInstance) {
  ReconcileEnv e;
  e.active("z", "a");
  e.active("b", "a-");
  e.active("a", "a");
  ASSERT_TRUE(e.control->mark_deleted({"a", "z"}, 1));
  ASSERT_TRUE(e.control->mark_deleted({"a-", "b"}, 1));
  ASSERT_TRUE(e.control->mark_deleted({"a", "a"}, 1));
  std::vector<std::string> marks;
  e.control->faults.set_hook(FakeOp::MarkPurged, [&](auto, const FakeCall& call) {
    marks.emplace_back(call.oid);
    return FakeAction::Proceed;
  });
  EXPECT_EQ(e.run().purged_buckets, 3U);
  EXPECT_EQ(marks, (std::vector<std::string>{"a.a", "a.z", "a-.b"}));
}

TEST(Reconcile, ChargesForPurgeListingsRemovalsAndMark) {
  ReconcileEnv e;
  deleted(e);
  e.check_tokens();
  for (int i = 0; i < 2500; ++i) {
    e.pools.set(FakePool::Schedule, std::to_string(i) + "..other.0.0", "k", "1");
  }
  auto s = e.run();
  EXPECT_EQ(s.purged_buckets, 1U);
  // Four lists, two thousand-name charges, one control read, five removals and a mark.
  EXPECT_EQ(e.clock.steady_now(), SteadyTime(std::chrono::seconds(12)));
}

TEST(Reconcile, CountsSuccessfulRemovalBeforeStopping) {
  ReconcileEnv e;
  deleted(e);
  std::stop_source source;
  e.schedule->faults.set_hook(FakeOp::Remove, [&](auto, const FakeCall&) {
    source.request_stop();
    return FakeAction::Proceed;
  });
  auto result = e.rec.run(false, e.out, source.get_token());
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error().error.kind, ErrorKind::kCancelled);
  EXPECT_EQ(result.error().summary.removed_oids, 1U);
  EXPECT_EQ(result.error().summary.errors, 0U);
  EXPECT_TRUE(e.pools.names(FakePool::Schedule).empty());
  EXPECT_EQ(e.counter->faults.calls(FakeOp::Remove), 0U);
  EXPECT_EQ(e.control->faults.calls(FakeOp::MarkPurged), 0U);
  EXPECT_TRUE(e.out.str().empty());
}

TEST(Reconcile, LogsSuccessfulMarkBeforeStopping) {
  ReconcileEnv e;
  deleted(e);
  std::stop_source source;
  e.control->faults.set_hook(FakeOp::MarkPurged, [&](auto, const FakeCall&) {
    source.request_stop();
    return FakeAction::Proceed;
  });
  auto result = e.rec.run(false, e.out, source.get_token());
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error().error.kind, ErrorKind::kCancelled);
  EXPECT_EQ(result.error().summary.purged_buckets, 1U);
  EXPECT_EQ(result.error().summary.removed_oids, 5U);
  EXPECT_EQ(result.error().summary.errors, 0U);
  EXPECT_NE(e.out.str().find(R"("removed":5,"errors":0,"purged":true)"), std::string::npos);
  EXPECT_EQ(e.out.str().find("reconcile_summary"), std::string::npos);
}

TEST(Reconcile, FormatsPartialSummaryAfterPurgeListingFailure) {
  for (bool state : {true, false}) {
    ReconcileEnv e;
    deleted(e);
    auto& faults = state ? e.state->faults : e.schedule->faults;
    faults.set_hook(FakeOp::List, [](auto, const FakeCall&) -> Result<FakeAction> {
      return fail(ErrorKind::kTransient, "offline");
    });
    auto result = e.rec.run(false, e.out);
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().error.kind, ErrorKind::kTransient);
    EXPECT_EQ(result.error().error.message, state
                                                ? "error listing state oids for purge: offline"
                                                : "error listing schedule oids for purge: offline");
    EXPECT_TRUE(e.out.str().empty());
    EXPECT_EQ(result.error().summary.line().value(),
              R"({"event":"reconcile_summary","controls":1,"counter_oids":0,"keys":0,"hints":0,)"
              R"("errors":0,"deleted_buckets":1,"purge_due_buckets":1,"purged_buckets":0,)"
              R"("removed_oids":0,"counter_pages":0,"state_pages":0})"
              "\n");
  }
}

TEST(Reconcile, LeavesDeletedAfterFailedRemoval) {
  ReconcileEnv e;
  deleted(e);
  e.counter->faults.set_hook(FakeOp::Remove, [](auto n, const FakeCall&) -> Result<FakeAction> {
    if (n == 1) {
      return fail(ErrorKind::kTransient, "remove");
    }
    return FakeAction::Proceed;
  });
  auto first = e.run();
  EXPECT_EQ(first.errors, 1U);
  EXPECT_EQ(first.removed_oids, 4U);
  EXPECT_EQ(first.purged_buckets, 0U);
  EXPECT_EQ(e.control->faults.calls(FakeOp::MarkPurged), 0U);
  EXPECT_EQ(e.control->read({"", "bk"}).value().reshard_status, "DELETED");
  EXPECT_NE(e.out.str().find(R"("errors":1,"purged":false)"), std::string::npos);
  auto second = e.run();
  EXPECT_EQ(second.errors, 0U);
  EXPECT_EQ(second.purged_buckets, 1U);
  EXPECT_EQ(second.removed_oids, 1U);
  EXPECT_EQ(e.control->faults.calls(FakeOp::MarkPurged), 1U);
}

TEST(Reconcile, RechecksControlAfterFailedOrUnconfirmedMark) {
  for (bool applied : {false, true}) {
    ReconcileEnv e;
    deleted(e);
    e.control->faults.set_hook(FakeOp::MarkPurged,
                               [&](auto n, const FakeCall&) -> Result<FakeAction> {
                                 if (n != 1) {
                                   return FakeAction::Proceed;
                                 }
                                 if (applied) {
                                   return FakeAction::LoseReply;
                                 }
                                 return fail(ErrorKind::kTransient, "mark");
                               });
    auto first = e.run();
    EXPECT_EQ(first.errors, 1U);
    EXPECT_EQ(first.removed_oids, 5U);
    EXPECT_EQ(first.purged_buckets, 0U);
    EXPECT_NE(e.out.str().find(R"("removed":5,"errors":1,"purged":false)"), std::string::npos);
    EXPECT_EQ(e.control->read({"", "bk"}).value().reshard_status, applied ? "PURGED" : "DELETED");
    auto second = e.run();
    EXPECT_EQ(second.errors, 0U);
    EXPECT_EQ(second.purged_buckets, applied ? 0U : 1U);
    EXPECT_EQ(second.purge_due_buckets, applied ? 0U : 1U);
    EXPECT_EQ(e.out.str().find("reconcile_purge") == std::string::npos, applied);
    EXPECT_EQ(e.control->read({"", "bk"}).value().reshard_status, "PURGED");
  }
}

TEST(Reconcile, RecoversFromStopOrFailureAtEveryStoreCall) {
  using enum FakeOp;
  const std::vector<FakeOp> expected{List,   Read,   Read,   Read,   Read,      List,
                                     Page,   Page,   Insert, List,   List,      Remove,
                                     Remove, Remove, Remove, Remove, MarkPurged};
  for (bool stop : {true, false}) {
    for (std::size_t at = 0; at < expected.size(); ++at) {
      SCOPED_TRACE(at);
      SCOPED_TRACE(stop);
      ReconcileEnv e;
      deleted(e);
      siblings(e);
      e.active();
      e.count("k");
      std::stop_source source;
      std::vector<FakeOp> calls;
      std::vector<FakePool> removals;
      bool inject = true;
      auto watch = [&](FakeFaults& faults, FakePool pool) {
        for (auto op : {List, Read, Page, Insert, Remove, MarkPurged}) {
          faults.set_hook(op, [&, pool](auto, const FakeCall& call) -> Result<FakeAction> {
            if (!inject) {
              return FakeAction::Proceed;
            }
            if (call.op == Remove) {
              removals.push_back(pool);
            }
            calls.push_back(call.op);
            if (calls.size() == at + 1) {
              if (stop) {
                source.request_stop();
                return fail(ErrorKind::kCancelled, "stop");
              }
              return fail(ErrorKind::kTransient, "failure");
            }
            return FakeAction::Proceed;
          });
        }
      };
      watch(e.control->faults, FakePool::Control);
      watch(e.state->faults, FakePool::State);
      watch(e.counter->faults, FakePool::Counter);
      watch(e.schedule->faults, FakePool::Schedule);
      auto result = e.rec.run(false, e.out, source.get_token());
      inject = false;
      ASSERT_GT(calls.size(), at);
      for (std::size_t i = 0; i <= at; ++i) {
        ASSERT_EQ(calls[i], expected[i]);
      }
      if (stop || expected[at] == List) {
        ASSERT_FALSE(result);
        EXPECT_EQ(result.error().error.kind, stop ? ErrorKind::kCancelled : ErrorKind::kTransient);
        EXPECT_EQ(result.error().summary.errors, 0U);
        EXPECT_EQ(calls.size(), at + 1);
        EXPECT_EQ(e.out.str().find("reconcile_summary"), std::string::npos);
      } else {
        ASSERT_TRUE(result);
        EXPECT_EQ(result->errors, 1U);
      }
      if (expected[at] == Remove || expected[at] == List || (stop && expected[at] != MarkPurged)) {
        EXPECT_EQ(e.control->faults.calls(MarkPurged), 0U);
      }
      if (expected[at] == MarkPurged) {
        EXPECT_EQ(removals,
                  (std::vector<FakePool>{FakePool::Schedule, FakePool::Counter, FakePool::Counter,
                                         FakePool::State, FakePool::State}));
      }
      intact(e);
      EXPECT_EQ(e.run().errors, 0U);
      EXPECT_EQ(e.control->read({"", "bk"}).value().reshard_status, "PURGED");
      EXPECT_TRUE(e.schedule->has_key("100..b.0.0", "k").value());
      EXPECT_EQ(e.pools.names(FakePool::State).size(), 6U);
      EXPECT_EQ(e.pools.names(FakePool::Counter).size(), 7U);
      EXPECT_EQ(e.pools.names(FakePool::Schedule).size(), 7U);
      intact(e);
    }
  }
}
}  // namespace
}  // namespace tiering::agent::test
