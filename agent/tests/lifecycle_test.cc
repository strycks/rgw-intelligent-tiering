// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/agent/lifecycle.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <latch>
#include <map>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <ostream>
#include <span>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "lifecycle_env.h"
#include "tiering/agent/config.h"
#include "tiering/agent/control_cache.h"
#include "tiering/agent/dispatch.h"
#include "tiering/agent/job.h"
#include "tiering/agent/lane.h"
#include "tiering/agent/metrics.h"
#include "tiering/agent/pending_cache.h"
#include "tiering/agent/scheduler.h"
#include "tiering/agent/worker.h"
#include "tiering/bounded_queue.h"
#include "tiering/clock.h"
#include "tiering/error.h"
#include "tiering/fake_pools.h"
#include "tiering/tiering_state.h"
#include "tiering/transition.h"

namespace tiering::agent::lifecycle_test {
namespace {

TEST(Lifecycle, WaitsForSchedulerListBeforeReturning) {
  ControlledClock clock{WallTime(200s)};
  FakePools pools;
  Config cfg = base_config();
  cfg.shutdown_grace_ms = 100;
  cfg.schedule_page_size = 10;

  std::atomic<int> running_ops{0};
  std::latch list_entered(1);
  std::latch release(1);

  auto sched_store = pools.schedule();
  sched_store->faults.set_hook(FakeOp::List, [&](std::size_t, const FakeCall&) {
    ++running_ops;
    list_entered.count_down();
    release.wait();
    --running_ops;
    return FakeAction::Proceed;
  });

  JobQueue queue(10);
  InflightSet inflight;
  Metrics metrics;
  Scheduler sched({.config = cfg,
                   .day_seconds = 60,
                   .clock = clock,
                   .store = std::move(sched_store),
                   .queue = queue,
                   .inflight = inflight,
                   .metrics = &metrics});

  std::stop_source stop;
  std::latch run_done(1);
  Result<void> run_res;
  SharedFixture wiring(cfg, clock, metrics, inflight);
  std::jthread runner([&] {
    run_res = run({.config = cfg,
                   .clock = clock,
                   .scheduler = sched,
                   .queue = queue,
                   .inflight = inflight,
                   .worker_shared = wiring.shared,
                   .metrics = &metrics},
                  stop.get_token());
    run_done.count_down();
  });

  list_entered.wait();
  stop.request_stop();
  EXPECT_FALSE(run_done.try_wait());

  release.count_down();
  run_done.wait();
  EXPECT_TRUE(run_res.has_value());
  EXPECT_EQ(running_ops.load(), 0);
}

TEST(Lifecycle, GraceExpiryCancelsTransitionAndKeepsPending) {
  ControlledClock clock{WallTime(200s)};
  FakePools pools;
  Config cfg = base_config();
  cfg.shutdown_grace_ms = 50;
  cfg.close_grace_ms = 10000;

  auto ctl = pools.control();
  ASSERT_TRUE(ctl->create({"", "b1"}, {"b1", 0, 1, "ACTIVE", 1, {}}));
  seed_state(pools, ".b1.0.0", "k1", {1, 0.0, 1, 2, 0, false, {}});

  FakeTransition client;
  std::latch trans_started(1);
  std::atomic<bool> canceled_seen{false};
  client.move = [&](const TransitionRequest&, const std::stop_token& stop) {
    trans_started.count_down();
    std::mutex m;
    std::condition_variable_any cv;
    std::unique_lock lock(m);
    cv.wait(lock, stop, [] { return false; });
    canceled_seen = stop.stop_requested();
    return fail(ErrorKind::kCancelled, "stopped");
  };

  Metrics metrics;
  InflightSet inflight;
  ControlCache controls;
  PendingCache pending;
  Backoff backoff{1ms, 2ms, [] { return 0.0; }};
  Breaker breaker(0, backoff, clock, metrics);
  Holdoff holdoff(0, backoff, clock, metrics);
  SafeBuffer buf;
  std::ostream out(&buf);
  Logger logger(out);
  WorkerShared shared{cfg,      60,       {1},     clock,   client,  metrics,
                      inflight, controls, pending, breaker, holdoff, {}};
  Worker worker(shared, {pools.state(), pools.counter(), pools.schedule(), pools.control(),
                         [id = 0ULL]() mutable { return ++id; }});

  JobQueue queue(10);
  ASSERT_EQ(queue.push(must_reserve(inflight, {1, {"", "b1"}, 0, 0, "k1"})), PushStatus::kAccepted);

  Scheduler sched({.config = cfg,
                   .day_seconds = 60,
                   .clock = clock,
                   .store = pools.schedule(),
                   .queue = queue,
                   .inflight = inflight,
                   .metrics = &metrics});

  std::stop_source stop;
  std::latch run_done(1);
  Result<void> run_res;
  std::jthread runner([&] {
    run_res = run({.config = cfg,
                   .clock = clock,
                   .scheduler = sched,
                   .workers = {&worker},
                   .queue = queue,
                   .inflight = inflight,
                   .worker_shared = shared,
                   .metrics = &metrics,
                   .logger = &logger},
                  stop.get_token());
    run_done.count_down();
  });

  trans_started.wait();
  stop.request_stop();
  while (!run_done.try_wait()) {
    if (clock.waiter_count() > 0) {
      clock.advance(50ms);
    }
    std::this_thread::yield();
  }
  run_done.wait();

  EXPECT_TRUE(run_res.has_value());
  EXPECT_TRUE(canceled_seen.load());
  const auto st = read_state(pools, ".b1.0.0", "k1");
  if (st.has_value()) {
    EXPECT_TRUE(st->pending.has_value());
  } else {
    ADD_FAILURE() << "expected persisted state";
  }
  EXPECT_EQ(metrics.result_deferred.load(), 1U);
  EXPECT_EQ(inflight.size(), 0U);
}

TEST(Lifecycle, OnceSinglePassWithDropDeferAndOpenDay) {
  ControlledClock clock{WallTime(150s)};
  FakePools pools;
  Config cfg = base_config();
  cfg.lease_ms = 3600000;
  cfg.transition_max_attempts = 3;

  auto ctl = pools.control();
  ASSERT_TRUE(ctl->create({"", "b_pending"}, {"bp", 0, 1, "ACTIVE", 1, {}}));
  ASSERT_TRUE(ctl->create({"", "b_open"}, {"bo", 0, 1, "ACTIVE", 1, {}}));

  pools.set(FakePool::Schedule, "1..b_missing.0.0", "k_ctl_missing", "1");
  pools.set(FakePool::Schedule, "1..b_pending.0.0", "k_pending", "1");
  pools.set(FakePool::Schedule, "2..b_open.0.0", "k_open", "1");
  seed_state(
      pools, ".b_pending.0.0", "k_pending",
      {1, 1.0, 1, -1, 0, false, PendingTransition{150000 + 3600000, "COLD", "0123456789abcdef"}});

  FakeTransition client;
  Metrics metrics;
  InflightSet inflight;
  ControlCache controls;
  PendingCache pending;
  Backoff backoff{1ms, 2ms, [] { return 0.0; }};
  Breaker breaker(0, backoff, clock, metrics);
  Holdoff holdoff(0, backoff, clock, metrics);
  SafeBuffer buf;
  std::ostream out(&buf);
  Logger logger(out);
  WorkerShared shared{cfg,      60,       {1},     clock,   client,  metrics,
                      inflight, controls, pending, breaker, holdoff, {}};
  Worker worker(shared, {pools.state(), pools.counter(), pools.schedule(), pools.control(),
                         [id = 0ULL]() mutable { return ++id; }});

  JobQueue queue(10);
  Scheduler sched({.config = cfg,
                   .day_seconds = 60,
                   .clock = clock,
                   .store = pools.schedule(),
                   .queue = queue,
                   .inflight = inflight,
                   .metrics = &metrics});

  const auto res = once({.config = cfg,
                         .clock = clock,
                         .scheduler = sched,
                         .workers = {&worker},
                         .queue = queue,
                         .inflight = inflight,
                         .worker_shared = shared,
                         .metrics = &metrics,
                         .logger = &logger},
                        {.closed_day = 1, .include_open_day = true}, {});

  EXPECT_EQ(res.status, OnceStatus::kOk);
  EXPECT_EQ(metrics.passes.load(), 1U);
  EXPECT_TRUE(has_schedule(pools, "1..b_missing.0.0", "k_ctl_missing"));
  EXPECT_TRUE(has_schedule(pools, "1..b_pending.0.0", "k_pending"));
  EXPECT_TRUE(has_schedule(pools, "2..b_open.0.0", "k_open"));
  EXPECT_EQ(res.summary.dropped, 1U);
  EXPECT_EQ(res.summary.deferred, 1U);
  EXPECT_EQ(res.summary.committed, 1U);
  EXPECT_EQ(inflight.size(), 0U);
}

TEST(Lifecycle, OnceSerializesSameKeyAndProbeDetectsOverlap) {
  struct OverlapProbe {
    std::mutex mu;
    std::condition_variable cv;
    int cur = 0;
    int max = 0;
    int enters = 0;
    int exits = 0;
    bool negative = false;
    bool wait_for_overlap = false;

    void enter() {
      bool reached = false;
      {
        const std::scoped_lock lock(mu);
        ++cur;
        ++enters;
        max = std::max(max, cur);
        if (cur >= 2) {
          reached = true;
        }
      }
      if (reached) {
        cv.notify_all();
        return;
      }
      if (wait_for_overlap) {
        // Wait for the concurrent call in the probe self-test instead of racing a fixed sleep.
        std::unique_lock lock(mu);
        cv.wait_for(lock, 5s, [&] { return max >= 2; });
      } else {
        std::this_thread::sleep_for(50ms);
      }
    }

    void exit() {
      const std::scoped_lock lock(mu);
      --cur;
      ++exits;
      if (cur < 0) {
        negative = true;
      }
    }
  };

  auto setup_pools = [&](FakePools& pools) {
    auto ctl = pools.control();
    ASSERT_TRUE(ctl->create({"", "b1"}, {"b1", 0, 1, "ACTIVE", 1, {}}));
    for (const char* oid : {"1..b1.0.0", "2..b1.0.0", "3..b1.0.0"}) {
      pools.set(FakePool::Schedule, oid, "k_same", "1");
    }
    pools.set(FakePool::Counter, ".b1.0.1.0", "k_same", "5");
  };

  ControlledClock clock{WallTime(300s)};
  Config cfg = base_config();
  cfg.transition_max_attempts = 3;

  {
    OverlapProbe probe;
    FakePools pools;
    setup_pools(pools);
    FakeTransition client;
    Metrics metrics;
    InflightSet inflight;
    ControlCache controls;
    PendingCache pending;
    Backoff backoff{1ms, 2ms, [] { return 0.0; }};
    Breaker breaker(0, backoff, clock, metrics);
    Holdoff holdoff(0, backoff, clock, metrics);
    WorkerShared shared{cfg,      60,       {1},     clock,   client,  metrics,
                        inflight, controls, pending, breaker, holdoff, [](const JobLog&) {}};
    auto make_worker = [&]() {
      auto counter = pools.counter();
      auto schedule = pools.schedule();
      counter->faults.set_hook(FakeOp::Read, [&](std::size_t, const FakeCall& call) {
        for (const auto& k : call.keys) {
          if (k == "k_same") {
            probe.enter();
            break;
          }
        }
        return FakeAction::Proceed;
      });
      schedule->faults.set_hook(FakeOp::RemoveKey, [&](std::size_t, const FakeCall& call) {
        if (call.key == "k_same") {
          probe.exit();
        }
        return FakeAction::Proceed;
      });
      return Worker(shared, {pools.state(), std::move(counter), std::move(schedule),
                             pools.control(), [id = 0ULL]() mutable { return ++id; }});
    };
    auto w0 = make_worker();
    auto w1 = make_worker();
    JobQueue queue(10);
    Scheduler sched({.config = cfg,
                     .day_seconds = 60,
                     .clock = clock,
                     .store = pools.schedule(),
                     .queue = queue,
                     .inflight = inflight,
                     .metrics = &metrics});

    const auto res = once({.config = cfg,
                           .clock = clock,
                           .scheduler = sched,
                           .workers = {&w0, &w1},
                           .queue = queue,
                           .inflight = inflight,
                           .worker_shared = shared,
                           .metrics = &metrics},
                          {.closed_day = 3}, {});
    EXPECT_EQ(res.status, OnceStatus::kOk);
    EXPECT_EQ(probe.max, 1);
    EXPECT_GE(probe.enters, 1);
    EXPECT_EQ(probe.enters, probe.exits);
    EXPECT_FALSE(probe.negative);
    EXPECT_EQ(probe.cur, 0);
    EXPECT_EQ(metrics.passes.load(), 1U);
    EXPECT_FALSE(has_schedule(pools, "1..b1.0.0", "k_same"));
    EXPECT_GE(res.summary.jobs, 1U);
  }

  {
    OverlapProbe probe;
    probe.wait_for_overlap = true;
    FakePools pools;
    setup_pools(pools);
    FakeTransition client;
    Metrics metrics;
    InflightSet inflight;
    ControlCache controls;
    PendingCache pending;
    Backoff backoff{1ms, 2ms, [] { return 0.0; }};
    Breaker breaker(0, backoff, clock, metrics);
    Holdoff holdoff(0, backoff, clock, metrics);
    WorkerShared shared{cfg,      60,       {1},     clock,   client,  metrics,
                        inflight, controls, pending, breaker, holdoff, [](const JobLog&) {}};
    auto make_worker = [&]() {
      auto counter = pools.counter();
      auto schedule = pools.schedule();
      counter->faults.set_hook(FakeOp::Read, [&](std::size_t, const FakeCall& call) {
        for (const auto& k : call.keys) {
          if (k == "k_same") {
            probe.enter();
            break;
          }
        }
        return FakeAction::Proceed;
      });
      schedule->faults.set_hook(FakeOp::RemoveKey, [&](std::size_t, const FakeCall& call) {
        if (call.key == "k_same") {
          probe.exit();
        }
        return FakeAction::Proceed;
      });
      return Worker(shared, {pools.state(), std::move(counter), std::move(schedule),
                             pools.control(), [id = 0ULL]() mutable { return ++id; }});
    };
    auto w0 = make_worker();
    auto w1 = make_worker();
    auto r1 = inflight.reserve({1, {"", "b1"}, 0, 0, "k_same"});
    auto r2 = inflight.reserve({2, {"", "b1"}, 0, 0, "k_same2"});
    ASSERT_TRUE(r1.has_value() && r2.has_value());
    (void)r2;
    Job j1{1, {"", "b1"}, 0, 0, "k_same"};
    Job j2{2, {"", "b1"}, 0, 0, "k_same"};
    InflightSet other_inflight;
    auto h1 = inflight.reserve({1, {"", "b1"}, 0, 0, "k_same_alt"});
    auto h2 = other_inflight.reserve(j2);
    ASSERT_TRUE(h1.has_value() && h2.has_value());
    (void)h1;
    std::jthread t1([&] { (void)w0.process(std::move(*r1)); });
    std::jthread t2([&] { (void)w1.process(std::move(*h2)); });
    t1.join();
    t2.join();
    (void)j1;
    EXPECT_EQ(probe.max, 2);
  }
}

TEST(Lifecycle, OnceWithLaneSerializesTransitions) {
  ControlledClock clock{WallTime(300s)};
  FakePools pools;
  Config cfg = base_config();
  cfg.transition_lane_size = 1;
  cfg.transition_lane_capacity = 1;
  cfg.transition_max_attempts = 3;

  auto ctl = pools.control();
  ASSERT_TRUE(ctl->create({"", "b1"}, {"b1", 0, 1, "ACTIVE", 1, {}}));
  for (const char* key : {"t1", "t2", "t3"}) {
    seed_state(pools, ".b1.0.0", key, {1, 2.0, 1, 3, 4, false, {}});
    pools.set(FakePool::Schedule, "3..b1.0.0", key, "1");
  }
  for (const char* key : {"r1", "r2"}) {
    seed_state(pools, ".b1.0.0", key, {1, 2.0, 2, 3, 2, false, {}});
    pools.set(FakePool::Schedule, "3..b1.0.0", key, "1");
    pools.set(FakePool::Counter, ".b1.0.1.0", key, "4");
  }

  std::atomic<int> cur{0};
  std::atomic<int> max_cur{0};
  FakeTransition client;
  client.move = [&](const TransitionRequest& req, const std::stop_token&) {
    const int c = ++cur;
    int prev = max_cur.load();
    while (c > prev && !max_cur.compare_exchange_weak(prev, c)) {
    }
    std::this_thread::sleep_for(5ms);
    --cur;
    return TransitionResponse{TransitionOutcome::kCompleted, 0, {}, 0, req.job_id, {}};
  };

  Metrics metrics;
  InflightSet inflight;
  ControlCache controls;
  PendingCache pending;
  Backoff backoff{1ms, 2ms, [] { return 0.0; }};
  Breaker breaker(0, backoff, clock, metrics);
  Holdoff holdoff(0, backoff, clock, metrics);
  SafeBuffer buf;
  std::ostream out(&buf);
  Logger logger(out);
  WorkerShared shared{cfg,      60,       {1},     clock,   client,  metrics,
                      inflight, controls, pending, breaker, holdoff, {}};

  auto make_res = [&]() -> WorkerResources {
    return {pools.state(), pools.counter(), pools.schedule(), pools.control(),
            [id = 0ULL]() mutable { return ++id; }};
  };
  TransitionLane lane(shared, make_res);
  Worker w0(shared, make_res());
  Worker w1(shared, make_res());
  JobQueue queue(10);
  Scheduler sched({.config = cfg,
                   .day_seconds = 60,
                   .clock = clock,
                   .store = pools.schedule(),
                   .queue = queue,
                   .inflight = inflight,
                   .metrics = &metrics});

  const auto res = once({.config = cfg,
                         .clock = clock,
                         .scheduler = sched,
                         .workers = {&w0, &w1},
                         .lane = &lane,
                         .queue = queue,
                         .inflight = inflight,
                         .worker_shared = shared,
                         .metrics = &metrics,
                         .logger = &logger},
                        {.closed_day = 3}, {});

  EXPECT_EQ(res.status, OnceStatus::kOk);
  EXPECT_EQ(res.summary.jobs, 5U);
  EXPECT_EQ(res.summary.committed, 5U);
  EXPECT_EQ(max_cur.load(), 1);
  EXPECT_EQ(buf.parse_lines().size(), 5U);
  EXPECT_EQ(inflight.size(), 0U);
}

TEST(Lifecycle, RunShutdownGraceExpiryStopsLaneAndLogsEveryJob) {
  ControlledClock clock{WallTime(300s)};
  FakePools pools;
  Config cfg = base_config();
  cfg.shutdown_grace_ms = 50;
  cfg.transition_lane_size = 1;
  cfg.transition_lane_capacity = 1;

  auto ctl = pools.control();
  ASSERT_TRUE(ctl->create({"", "b1"}, {"b1", 0, 1, "ACTIVE", 1, {}}));
  seed_state(pools, ".b1.0.0", "k_trans1", {1, 2.0, 1, 3, 4, false, {}});
  seed_state(pools, ".b1.0.0", "k_trans2", {1, 2.0, 1, 3, 4, false, {}});
  const auto orig_j2 = pools.get(FakePool::State, ".b1.0.0", "k_trans2");

  std::mutex claim_mu;
  std::string raw_cas1_j1;
  std::string claim_job_id_j1;
  std::string trans_job_id_j1;
  std::atomic<int> cas_j2{0};
  std::atomic<int> trans_j2{0};

  auto make_res = [&]() -> WorkerResources {
    auto state = pools.state();
    state->faults.set_hook(FakeOp::Swap, [&](std::size_t, const FakeCall& call) {
      if (call.key == "k_trans1") {
        const std::scoped_lock lock(claim_mu);
        if (raw_cas1_j1.empty()) {
          raw_cas1_j1 = std::string(call.desired);
          if (auto st = decode_tiering_state(std::as_bytes(std::span(raw_cas1_j1)));
              st && st->pending) {
            claim_job_id_j1 = st->pending->job_id;
          }
        }
      }
      if (call.key == "k_trans2") {
        ++cas_j2;
      }
      return FakeAction::Proceed;
    });
    return {std::move(state), pools.counter(), pools.schedule(), pools.control(),
            [id = 0ULL]() mutable { return ++id; }};
  };

  std::latch j1_running(1);
  FakeTransition client;
  client.move = [&](const TransitionRequest& req,
                    const std::stop_token& stop) -> Result<TransitionResponse> {
    if (req.object.storage_key == "k_trans1") {
      {
        const std::scoped_lock lock(claim_mu);
        trans_job_id_j1 = req.job_id;
      }
      j1_running.count_down();
      std::mutex m;
      std::condition_variable_any cv;
      std::unique_lock lock(m);
      cv.wait(lock, stop, [] { return false; });
      return fail(ErrorKind::kCancelled, "stopped");
    }
    ++trans_j2;
    return TransitionResponse{TransitionOutcome::kCompleted, 0, {}, 0, req.job_id, {}};
  };

  Metrics metrics;
  InflightSet inflight;
  ControlCache controls;
  PendingCache pending;
  Backoff backoff{1ms, 2ms, [] { return 0.0; }};
  Breaker breaker(0, backoff, clock, metrics);
  Holdoff holdoff(0, backoff, clock, metrics);
  SafeBuffer buf;
  std::ostream out(&buf);
  Logger logger(out);
  WorkerShared shared{cfg,      60,       {1},     clock,   client,  metrics,
                      inflight, controls, pending, breaker, holdoff, {}};

  TransitionLane lane(shared, make_res);
  Worker w0(shared, make_res());
  JobQueue queue(10);
  ASSERT_EQ(queue.push(must_reserve(inflight, {3, {"", "b1"}, 0, 0, "k_trans1"})),
            PushStatus::kAccepted);
  ASSERT_EQ(queue.push(must_reserve(inflight, {3, {"", "b1"}, 0, 0, "k_trans2"})),
            PushStatus::kAccepted);

  Scheduler sched({.config = cfg,
                   .day_seconds = 60,
                   .clock = clock,
                   .store = pools.schedule(),
                   .queue = queue,
                   .inflight = inflight,
                   .metrics = &metrics});

  std::stop_source stop;
  std::latch run_done(1);
  Result<void> run_res;
  std::jthread runner([&] {
    run_res = run({.config = cfg,
                   .clock = clock,
                   .scheduler = sched,
                   .workers = {&w0},
                   .lane = &lane,
                   .queue = queue,
                   .inflight = inflight,
                   .worker_shared = shared,
                   .metrics = &metrics,
                   .logger = &logger},
                  stop.get_token());
    run_done.count_down();
  });

  j1_running.wait();
  while (metrics.transition_lane_active.load() != 1 || metrics.transition_lane_queued.load() != 1) {
    std::this_thread::yield();
  }

  stop.request_stop();
  while (!run_done.try_wait()) {
    if (clock.waiter_count() > 0) {
      clock.advance(50ms);
    }
    std::this_thread::yield();
  }
  run_done.wait();

  EXPECT_TRUE(run_res.has_value());
  EXPECT_EQ(inflight.size(), 0U);
  EXPECT_EQ(cas_j2.load(), 0);
  EXPECT_EQ(trans_j2.load(), 0);
  EXPECT_EQ(pools.get(FakePool::State, ".b1.0.0", "k_trans1"), raw_cas1_j1);
  EXPECT_EQ(pools.get(FakePool::State, ".b1.0.0", "k_trans2"), orig_j2);
  EXPECT_EQ(trans_job_id_j1, claim_job_id_j1);

  std::map<std::string, nlohmann::json> by_key;
  for (const auto& entry : buf.parse_lines()) {
    if (entry["event"] == "job") {
      const auto key_hex = entry["key_hex"].get<std::string>();
      ASSERT_FALSE(by_key.contains(key_hex));
      by_key[key_hex] = entry;
    }
  }
  ASSERT_EQ(by_key.size(), 2U);
  const auto& log1 = by_key.at(key_to_hex("k_trans1"));
  EXPECT_EQ(log1["path"], "transition");
  EXPECT_EQ(log1["result"], "deferred");
  const auto& log2 = by_key.at(key_to_hex("k_trans2"));
  EXPECT_EQ(log2["result"], "dropped");
  EXPECT_EQ(log2["drop_reason"], "transition_lane_canceled");
}

}  // namespace
}  // namespace tiering::agent::lifecycle_test
