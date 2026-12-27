// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <utility>
#include <vector>

#include "tiering/agent/config.h"
#include "tiering/agent/control_cache.h"
#include "tiering/agent/dispatch.h"
#include "tiering/agent/job.h"
#include "tiering/agent/metrics.h"
#include "tiering/agent/pending_cache.h"
#include "tiering/agent/worker.h"
#include "tiering/clock.h"
#include "tiering/error.h"
#include "tiering/fake_clock.h"
#include "tiering/fake_pools.h"
#include "tiering/store.h"
#include "tiering/tiering_state.h"
#include "tiering/transition.h"

namespace tiering::agent::test {
using namespace std::chrono_literals;
using Out = TransitionOutcome;

struct Client final : TransitionClient {
  using Callback = std::function<Result<TransitionResponse>(const TransitionRequest&)>;
  ObjectSnapshot object{42, 0, 1024, "STANDARD", true, true};
  std::atomic<int> discoveries{}, moves{};
  Callback lookup, move;

  Result<TransitionResponse> discover(const TransitionRequest& req, std::chrono::nanoseconds,
                                      std::stop_token) override {
    ++discoveries;
    if (lookup) {
      return lookup(req);
    }
    return TransitionResponse{Out::kDiscovered, 0, object, 0, req.job_id, {}};
  }

  Result<TransitionResponse> transition(const TransitionRequest& req, std::chrono::nanoseconds,
                                        std::stop_token) override {
    ++moves;
    if (move) {
      return move(req);
    }
    return TransitionResponse{Out::kCompleted, 0, {}, 0, req.job_id, {}};
  }

  void answer(Out out, int code = 0) {
    lookup = [=](const auto& req) { return TransitionResponse{out, code, {}, 0, req.job_id, {}}; };
  }
};

inline FakeFaults::Hook failure(ErrorKind kind) {
  return [kind](auto, const auto&) -> Result<FakeAction> { return fail(kind, "fault"); };
}

inline FakeAction lose(std::size_t, const FakeCall&) { return FakeAction::LoseReply; }

struct Env {
  FakePools pools;
  Config cfg;
  FakeClock clock{WallTime(6020s)};
  Metrics metrics;
  Client client;
  InflightSet inflight;
  PendingCache cache;
  ControlCache controls;
  Backoff delay{1s, 2s, [] { return 0.; }};
  Breaker breaker;
  Holdoff holdoff;
  std::vector<JobLog> logs;
  WorkerShared shared{cfg,
                      60,
                      {1},
                      clock,
                      client,
                      metrics,
                      inflight,
                      controls,
                      cache,
                      breaker,
                      holdoff,
                      [this](const JobLog& l) {
                        EXPECT_EQ(inflight.size(), 0U);
                        EXPECT_EQ(metrics.jobs_done.load(), logs.size() + 1);
                        logs.push_back(l);
                      }};
  Job j{99, {"", "b1"}, 0, 0, "key"};

  WorkerResources resources() {
    return WorkerResources{pools.state(), pools.counter(), pools.schedule(), pools.control(),
                           [id = 0ULL]() mutable { return ++id; }};
  }

  WorkerResources stores = resources();
  FakeFaults& state = static_cast<FakeStore<StateStore>&>(*stores.state).faults;
  FakeFaults& counters = static_cast<FakeStore<CounterStore>&>(*stores.counters).faults;
  FakeFaults& schedule = static_cast<FakeStore<ScheduleStore>&>(*stores.schedule).faults;
  FakeFaults& control = static_cast<FakeStore<ControlStore>&>(*stores.control).faults;
  WorkerHooks hooks;
  std::optional<Worker> worker;

  explicit Env(bool guards = true)
      : breaker(guards ? 3 : 0, delay, clock, metrics),
        holdoff(guards ? 100U : 0U, delay, clock, metrics) {
    cfg.policy = {0.5, {{"STANDARD", {}, 1}, {"COLD", {}, 0.25}, {"GLACIER", {}, 0}}, 0, 1, 3650};
    cfg.close_grace_ms = 10000;
    cfg.gc_spread_days = 1;
    EXPECT_TRUE(stores.control->create(j.bucket, {"mybucket", 0, 1, "ACTIVE", 1, {}}));
    pools.set(FakePool::Schedule, "99..b1.0.0", j.key, "1");
  }

  void count(std::int64_t n, int id = 1) {
    pools.set(FakePool::Counter, ".b1.0." + std::to_string(id) + ".0", j.key, std::to_string(n));
  }

  void seed(const TieringState& st) {
    auto data = encode_tiering_state(st);
    ASSERT_TRUE(data);
    pools.set(FakePool::State, ".b1.0.0", j.key,
              {reinterpret_cast<const char*>(data->data()), data->size()});
  }

  auto raw() { return pools.get(FakePool::State, ".b1.0.0", j.key); }

  TieringState current() {
    auto bytes = raw().value_or("");
    return decode_tiering_state(std::as_bytes(std::span(bytes))).value();
  }

  static PendingTransition claim(const TieringState& s) {
    if (!s.pending) {
      throw std::logic_error("missing claim");
    }
    return *s.pending;
  }

  void dead(int n = 4, int next = 99) { seed({3, 0, 97, next, n, true, {}}); }

  void pending(std::uint64_t lease = 1, std::string target = "COLD") {
    seed({3, 0.5, 97, -1, 4, false,
          PendingTransition{lease, std::move(target), "0123456789abcdef"}});
  }

  bool has(int day) {
    return pools.get(FakePool::Schedule, std::to_string(day) + "..b1.0.0", j.key).has_value();
  }

  InflightSet::Reservation reserve() {
    auto r = inflight.reserve(j);
    if (!r) {
      throw std::logic_error("duplicate job");
    }
    return std::move(*r);
  }

  JobLog run(const std::stop_token& stop = {}) {
    if (!worker) {
      worker.emplace(shared, std::move(stores), hooks);
    }
    return worker->process(reserve(), stop);
  }

  void open() {
    for (int i = 0; i < 3; ++i) {
      breaker.record_failure();
    }
  }
};
}  // namespace tiering::agent::test
