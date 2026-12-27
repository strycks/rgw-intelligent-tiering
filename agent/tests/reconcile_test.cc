// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/agent/reconcile.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <nlohmann/json.hpp>
#include <random>
#include <span>
#include <sstream>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "reconcile_env.h"
#include "tiering/clock.h"
#include "tiering/error.h"
#include "tiering/fake_pools.h"
#include "tiering/rados_names.h"
#include "tiering/store.h"

namespace tiering::agent::test {
using namespace std::chrono_literals;

TEST(Reconcile, HintsOnlyUnevaluatedTotals) {
  ReconcileEnv e;
  e.active();
  e.count("k1", "5");
  e.last("k1", 4);
  e.count("k2", "3");
  e.count("k3", "4");
  e.last("k3", 4);
  e.count("k4", "2");
  e.last("k4", 2, true);
  e.count("k5", "10", ".b.0.99.0");
  e.count("k6", "10", ".b.0.1.1");
  auto s = e.run();
  EXPECT_EQ(s.controls, 1U);
  EXPECT_EQ(s.counter_oids, 1U);
  EXPECT_EQ(s.keys, 4U);
  EXPECT_EQ(s.hints, 2U);
  EXPECT_EQ(s.errors, 0U);
  EXPECT_EQ(e.schedule->read_page("100..b.0.0", "", 10).value().keys,
            (std::vector<std::string>{"k1", "k2"}));
}

TEST(Reconcile, OrdersShardsByFullStateName) {
  ReconcileEnv e;
  for (const std::string b : {"z", "b", "b.0", "x", "m", "a"}) {
    e.active(b);
    e.count(b, "1", "." + b + (b == "x" ? ".1" : ".0") + ".1.0");
  }
  auto s = e.run();
  EXPECT_EQ(s.counter_oids, 5U);
  EXPECT_EQ(s.hints, 5U);
  std::istringstream lines(e.out.str());
  for (const std::string b : {"a", "b", "b.0", "m", "z"}) {
    std::string line;
    ASSERT_TRUE(std::getline(lines, line));
    EXPECT_EQ(nlohmann::json::parse(line).at("bucket_instance"), b);
    EXPECT_TRUE(e.schedule->has_key("100.." + b + ".0.0", b).value());
  }
}

TEST(Reconcile, MergesPagesInKeyOrderAndChargesEachAccess) {
  for (bool dry : {false, true}) {
    ReconcileEnv e;
    e.active();
    e.config.schedule_page_size = 2;
    e.check_tokens();
    for (auto key : {"a", "c", "d", "f"}) {
      e.count(key);
    }
    for (auto key : {"a", "b", "f"}) {
      e.count(key, "2", ".b.0.2.0");
    }
    e.last("a", 3);
    e.last("b", 1);
    e.last("d", 1);
    e.last("e", 9);
    e.last("f", 2);
    auto s = e.run(dry);
    EXPECT_EQ(s.keys, 5U);
    EXPECT_EQ(s.counter_pages, 4U);
    EXPECT_EQ(s.state_pages, 3U);
    EXPECT_EQ(s.hints, 3U);
    EXPECT_EQ(s.errors, 0U);
    EXPECT_EQ(e.state->faults.calls(FakeOp::Read), 0U);
    EXPECT_EQ(e.counter->faults.calls(FakeOp::Read), 0U);
    EXPECT_EQ(e.schedule->faults.calls(FakeOp::Insert), dry ? 0U : 3U);
    EXPECT_EQ(e.clock.steady_now(), SteadyTime(dry ? 9s : 12s));
    std::istringstream lines(e.out.str());
    for (auto hex : {"62", "63", "66"}) {
      std::string line;
      ASSERT_TRUE(std::getline(lines, line));
      auto json = nlohmann::json::parse(line);
      EXPECT_EQ(json.at("key_hex"), hex);
      EXPECT_EQ(json.at("inserted"), !dry);
    }
  }
}

// The ordinary fake starts strictly after "", so inject the initial empty key once.
struct EmptyFirstPage final : CounterStore {
  explicit EmptyFirstPage(CounterStore& store) : base(store) {}

  CounterStore& base;
  bool first = true;

  Result<Page<KeyValue>> read_page(std::string_view oid, std::string_view after,
                                   std::size_t size) override {
    if (oid == ".b.0.1.0" && first) {
      first = false;
      EXPECT_TRUE(after.empty());
      EXPECT_EQ(size, 1U);
      return Page<KeyValue>{{{"", "1"}}, true};
    }
    return base.read_page(oid, after, size);
  }

  Result<void> list_objects(const ObjectVisitor& visit, std::stop_token stop) override {
    return base.list_objects(visit, std::move(stop));
  }

  std::vector<ReadResult> read_each(std::span<const std::string>, std::string_view) override {
    ADD_FAILURE();
    return {};
  }

  Result<std::map<std::string, std::string>> read(std::string_view,
                                                  std::span<const std::string>) override {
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

TEST(Reconcile, KeepsAnEmptyKeyAsThePageBound) {
  for (bool paired : {false, true}) {
    SCOPED_TRACE(paired);
    ReconcileEnv e;
    e.active();
    e.config.schedule_page_size = 1;
    e.count("b");
    if (paired) {
      e.count("a");
      e.count("a", "1", ".b.0.2.0");
      e.count("b", "1", ".b.0.2.0");
      e.last("a", 1);
    }
    EmptyFirstPage counters(*e.counter);
    Reconciler rec{e.config, 60, {1, 2}, e.clock, *e.state, counters, *e.schedule, *e.control};
    auto result = rec.run(false, e.out);
    ASSERT_TRUE(result);
    EXPECT_EQ(result->errors, 0U);
    EXPECT_EQ(result->keys, paired ? 3U : 2U);
    EXPECT_EQ(result->hints, result->keys);
    EXPECT_EQ(result->counter_pages, paired ? 5U : 2U);
    EXPECT_TRUE(e.schedule->has_key("100..b.0.0", "b").value());
    EXPECT_EQ(e.schedule->has_key("100..b.0.0", "a").value(), paired);
  }
}

TEST(Reconcile, DescribesClockAndDiscoveryFailures) {
  ReconcileEnv e;
  e.clock.set_wall(WallTime(-1s));
  auto result = e.rec.run(false, e.out);
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error().error.kind, ErrorKind::kInvalid);
  EXPECT_EQ(result.error().error.message,
            "failed to compute today day index: unix seconds cannot be negative");
  for (bool control : {true, false}) {
    ReconcileEnv env;
    auto& faults = control ? env.control->faults : env.counter->faults;
    faults.set_hook(FakeOp::List, [](auto, const FakeCall&) -> Result<FakeAction> {
      return fail(ErrorKind::kPermanent, "denied", 13);
    });
    auto listed = env.rec.run(false, env.out);
    ASSERT_FALSE(listed);
    EXPECT_EQ(listed.error().error.kind, ErrorKind::kPermanent);
    EXPECT_EQ(listed.error().error.code, 13);
    EXPECT_EQ(listed.error().error.message, control ? "error listing control oids: denied"
                                                    : "error listing counter oids: denied");
  }
}

TEST(Reconcile, WaitsForTheNextCounterPage) {
  ReconcileEnv e;
  e.active();
  e.config.schedule_page_size = 2;
  e.count("a");
  e.count("c", "4");
  for (auto key : {"a", "b", "c"}) {
    e.count(key, "1", ".b.0.2.0");
  }
  e.last("c", 4);
  auto s = e.run();
  EXPECT_EQ(s.keys, 3U);
  EXPECT_EQ(s.hints, 3U);
  EXPECT_EQ(e.schedule->read_page("100..b.0.0", "", 10).value().keys,
            (std::vector<std::string>{"a", "b", "c"}));
}

TEST(Reconcile, SkipsZeroAndIsolatesBadKeys) {
  ReconcileEnv e;
  e.active();
  e.count("zero", "0");
  EXPECT_EQ(e.run().state_pages, 0U);
  e.count("overflow", "9223372036854775807");
  e.count("overflow", "1", ".b.0.2.0");
  auto first = e.run();
  EXPECT_EQ(first.errors, 1U);
  EXPECT_EQ(first.hints, 0U);
  e.count("valid", "5");
  e.count("bad", "01");
  e.count("corrupt");
  e.pools.set(FakePool::State, ".b.0.0", "corrupt", "bad");
  auto s = e.run();
  EXPECT_EQ(s.errors, 3U);
  EXPECT_EQ(s.hints, 1U);
  EXPECT_EQ(s.keys, 5U);
  EXPECT_TRUE(e.schedule->has_key("100..b.0.0", "valid").value());
}

TEST(Reconcile, ChargesForUnmatchedCounterNames) {
  ReconcileEnv e;
  e.active();
  e.check_tokens();
  for (int i = 0; i < 2500; ++i) {
    e.count("dummy", "1", counter_oid("", "other", 0, 1, i));
  }
  e.count("k", "5");
  e.last("k", 1);
  auto s = e.run();
  EXPECT_EQ(s.hints, 1U);
  EXPECT_EQ(s.errors, 0U);
  EXPECT_EQ(e.clock.steady_now(), SteadyTime(7s));
}

TEST(Reconcile, UsesPageValueEvenAfterConcurrentDeletion) {
  ReconcileEnv e;
  e.active();
  e.count("k", "5");
  e.state->faults.set_hook(FakeOp::Page, [&](auto, const FakeCall&) {
    EXPECT_TRUE(e.pools.counter()->remove_object(".b.0.1.0"));
    return FakeAction::Proceed;
  });
  auto s = e.run();
  EXPECT_EQ(s.state_pages, 1U);
  EXPECT_EQ(s.keys, 1U);
  EXPECT_EQ(s.hints, 1U);
  EXPECT_EQ(s.errors, 0U);
  EXPECT_EQ(e.counter->faults.calls(FakeOp::Read), 0U);
  EXPECT_EQ(e.schedule->faults.calls(FakeOp::Insert), 1U);
}

TEST(Reconcile, PageErrorsEndOnlyOneShard) {
  ReconcileEnv e;
  e.config.schedule_page_size = 1;
  for (const std::string b : {"b1", "b2", "b3"}) {
    e.active(b);
    e.count("k1", "5", "." + b + ".0.1.0");
  }
  e.count("k2", "5", ".b1.0.1.0");
  auto fault = [](auto, const FakeCall& call) -> Result<FakeAction> {
    if (call.key == "k1" || call.oid == ".b2.0.0") {
      return fail(ErrorKind::kTransient, "page");
    }
    return FakeAction::Proceed;
  };
  e.counter->faults.set_hook(FakeOp::Page, fault);
  e.state->faults.set_hook(FakeOp::Page, fault);
  auto s = e.run();
  EXPECT_EQ(s.errors, 2U);
  EXPECT_EQ(s.hints, 2U);
  EXPECT_TRUE(e.schedule->has_key("100..b1.0.0", "k1").value());
  EXPECT_FALSE(e.schedule->has_key("100..b1.0.0", "k2").value());
  EXPECT_TRUE(e.schedule->has_key("100..b3.0.0", "k1").value());
  ReconcileEnv invalid;
  invalid.active();
  invalid.count("k");
  invalid.counter->faults.set_hook(FakeOp::Page, [](auto, const FakeCall&) -> Result<FakeAction> {
    return fail(ErrorKind::kInvalid, "counter");
  });
  auto bad = invalid.run();
  EXPECT_EQ(bad.errors, 1U);
  EXPECT_EQ(bad.hints, 0U);
}

TEST(Reconcile, DiscoversOnlyReadableControls) {
  for (bool malformed : {false, true}) {
    ReconcileEnv e;
    for (const std::string b : {"b1", "b2", "b3"}) {
      e.active(b);
      e.count("k1", "3", "." + b + ".0.1.0");
    }
    e.pools.set(FakePool::State, ".b9.0.0", "key", "value");
    if (malformed) {
      e.pools.set(FakePool::Control, "nodot", "key", "value");
    }
    e.control->faults.set_hook(FakeOp::Read, [&](auto, const FakeCall& call) -> Result<FakeAction> {
      if (call.oid == ".b2") {
        return fail(malformed ? ErrorKind::kInvalid : ErrorKind::kTransient, "control");
      }
      if (malformed && call.oid == ".b3") {
        return fail(ErrorKind::kNotFound, "gone");
      }
      return FakeAction::Proceed;
    });
    auto s = e.run();
    EXPECT_EQ(s.errors, malformed ? 3U : 1U);
    EXPECT_EQ(s.controls, malformed ? 1U : 2U);
    EXPECT_EQ(s.hints, s.controls);
    EXPECT_EQ(e.control->faults.calls(FakeOp::Read), 3U);
    EXPECT_EQ(e.state->faults.calls(FakeOp::List), 0U);
    EXPECT_TRUE(e.schedule->has_key("100..b1.0.0", "k1").value());
    EXPECT_FALSE(e.schedule->has_key("100..b2.0.0", "k1").value());
  }
}

TEST(Reconcile, StopsDuringStateReadOrFirstInsert) {
  for (bool page : {false, true}) {
    ReconcileEnv e;
    e.active();
    e.count("a");
    e.count("b");
    e.count("c");
    std::stop_source source;
    auto hook = [&](auto, const FakeCall&) {
      source.request_stop();
      return FakeAction::Proceed;
    };
    if (page) {
      e.state->faults.set_hook(FakeOp::Page, hook);
    } else {
      e.schedule->faults.set_hook(FakeOp::Insert, hook);
    }
    auto result = e.rec.run(false, e.out, source.get_token());
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().error.kind, ErrorKind::kCancelled);
    EXPECT_EQ(result.error().summary.keys, 1U);
    EXPECT_EQ(result.error().summary.errors, 0U);
    EXPECT_EQ(e.schedule->faults.calls(FakeOp::Insert), page ? 0U : 1U);
    EXPECT_EQ(result.error().summary.hints, page ? 0U : 1U);
    EXPECT_EQ(e.out.str().find(R"("inserted":true)") == std::string::npos, page);
    EXPECT_EQ(e.out.str().find("reconcile_summary"), std::string::npos);
  }
}

TEST(Reconcile, MatchesInMemoryTotalsAcrossSparsePages) {
  std::mt19937 random(78243);
  for (int round = 0; round < 1000; ++round) {
    SCOPED_TRACE(round);
    ReconcileEnv e;
    e.active();
    e.config.schedule_page_size = 1 + round % 5;
    e.rec.ingress_ids = {7, 1, 4};
    std::map<std::string, std::vector<int>> values;
    std::map<std::string, int> states;
    for (int i = 0; i < 25; ++i) {
      std::string key = std::to_string(random() % 1000) + static_cast<char>(1 + random() % 255);
      if (values.contains(key) || states.contains(key)) {
        continue;
      }
      for (auto ingress : e.rec.ingress_ids) {
        if (random() % 3 == 0) {
          continue;
        }
        int n = static_cast<int>(random() % 16);
        values[key].push_back(n);
        e.count(key,
                n == 15   ? "bad"
                : n == 14 ? "9223372036854775807"
                          : std::to_string(n),
                counter_oid("", "b", 0, ingress, 0));
      }
      if (random() % 3 != 0) {
        int n = static_cast<int>(random() % 24);
        states[key] = n;
        if (n == 23) {
          e.pools.set(FakePool::State, ".b.0.0", key, "bad");
        } else {
          e.last(key, n);
        }
      }
    }
    std::vector<std::string> hints;
    std::size_t errors = 0;
    for (const auto& [key, counts] : values) {
      std::uint64_t sum = 0;
      bool bad = false;
      for (int n : counts) {
        sum += n == 14 ? static_cast<std::uint64_t>(INT64_MAX) : static_cast<std::uint64_t>(n);
        if (n == 15 || sum > INT64_MAX) {
          bad = true;
          break;
        }
      }
      if (bad || (sum && states[key] == 23)) {
        ++errors;
      } else if (sum > static_cast<std::uint64_t>(states[key])) {
        hints.push_back(key);
      }
    }
    auto s = e.run();
    ASSERT_EQ(s.keys, values.size());
    ASSERT_EQ(s.errors, errors);
    ASSERT_EQ(s.hints, hints.size());
    ASSERT_EQ(e.schedule->read_page("100..b.0.0", "", 100).value().keys, hints);
  }
}
}  // namespace tiering::agent::test
