// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/agent/lane.h"

#include <gtest/gtest.h>

#include <atomic>
#include <barrier>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <latch>
#include <map>
#include <mutex>
#include <set>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>

#include "tiering/agent/job.h"
#include "tiering/agent/metrics.h"
#include "tiering/agent/worker.h"
#include "tiering/clock.h"
#include "tiering/fake_pools.h"
#include "tiering/transition.h"
#include "worker_env.h"

namespace tiering::agent::test {
namespace {
struct LaneEnv : Env {
  std::mutex mutex;
  std::map<std::string, JobLog> done;
  std::latch active{1}, release{1};

  LaneEnv() {
    cfg.transition_lane_capacity = 1;
    shared.emit = [this](const JobLog& l) {
      const std::scoped_lock lock(mutex);
      EXPECT_TRUE(done.emplace(l.key_hex, l).second);
    };
    client.move = [this](const TransitionRequest& req) {
      if (req.object.storage_key == "a") {
        active.count_down();
        release.wait();
      }
      return TransitionResponse{Out::kCompleted, 0, {}, 0, req.job_id, {}};
    };
  }

  void submit(Worker& w, TransitionLane& lane, const std::string& key, int n = 1,
              const std::stop_token& stop = {}) {
    Job job = j;
    job.key = key;
    pools.set(FakePool::Counter, ".b1.0.1.0", key, std::to_string(n));
    pools.set(FakePool::Schedule, "99..b1.0.0", key, "1");
    auto held = inflight.reserve(job);
    if (!held) {
      ADD_FAILURE();
      return;
    }
    w.handle(std::move(*held), lane, stop);
  }

  void drained(std::size_t count) {
    EXPECT_EQ(inflight.size(), 0U);
    EXPECT_EQ(metrics.transition_lane_active, 0);
    EXPECT_EQ(metrics.transition_lane_queued, 0);
    EXPECT_EQ(metrics.jobs_done, count);
    EXPECT_EQ(done.size(), count);
  }
};

TEST(TransitionLane, FastJobFinishesWhileClaimHoldsReservation) {
  LaneEnv e;
  Worker w(e.shared, e.resources());
  TransitionLane lane(e.shared, [&] { return e.resources(); });
  e.submit(w, lane, "a");
  e.active.wait();
  e.submit(w, lane, "b", 4);
  e.j.key = "a";
  EXPECT_FALSE(e.inflight.reserve(e.j));
  EXPECT_EQ(e.done.at("62").path, "recalc");
  EXPECT_FALSE(e.done.at("62").lane_wait_ms);
  e.release.count_down();
  lane.close();
  lane.wait();
  e.drained(2);
  EXPECT_TRUE(e.inflight.reserve(e.j));
  EXPECT_EQ(e.done.at("61").result, "committed");
}

TEST(TransitionLane, RechecksDayBreakerAndLeaseWhenDequeued) {
  for (const std::string mode : {"day", "breaker", "lease"}) {
    LaneEnv e;
    e.shared.day_seconds = 86400;
    e.clock.set_wall(WallTime(100 * 86400s + 20s));
    Worker w(e.shared, e.resources());
    std::atomic<std::uint64_t> lease{};
    WorkerHooks hooks;
    hooks.after_commit = [&] {
      if (mode == "breaker") {
        e.open();
      }
    };
    hooks.after_claim = [&] {
      if (e.pools.get(FakePool::State, ".b1.0.0", "b")) {
        e.j.key = "b";
        lease = Env::claim(e.current()).lease_until_unix_ms;
      }
    };
    TransitionLane lane(e.shared, [&] { return e.resources(); }, hooks);
    e.submit(w, lane, "a");
    e.active.wait();
    e.submit(w, lane, "b");
    EXPECT_EQ(e.metrics.transition_lane_queued, 1);
    if (mode == "day") {
      e.clock.advance(24h);
    } else {
      e.clock.advance(10min);
    }
    e.release.count_down();
    lane.close();
    lane.wait();
    e.drained(2);
    const auto& l = e.done.at("62");
    EXPECT_EQ(l.lane_wait_ms, mode == "day" ? 86400000 : 600000);
    if (mode == "lease") {
      EXPECT_EQ(lease.load(), 8640620000ULL + 3600000);
      EXPECT_EQ(l.result, "committed");
    } else {
      EXPECT_EQ(l.drop_reason,
                mode == "day" ? "transition_day_changed" : "transition_breaker_open");
      EXPECT_EQ(e.client.moves, 1);
      EXPECT_FALSE(e.pools.get(FakePool::State, ".b1.0.0", "b"));
      EXPECT_TRUE(e.pools.get(FakePool::Schedule, "99..b1.0.0", "b"));
    }
  }
}

TEST(TransitionLane, IndependentThreadsRetryConcurrently) {
  LaneEnv e;
  e.cfg.transition_lane_size = 2;
  std::barrier both(2);
  std::mutex mutex;
  std::set<std::string> seen;
  e.client.move = [&](const TransitionRequest& req) {
    bool first = false;
    {
      const std::scoped_lock lock(mutex);
      first = seen.insert(req.object.storage_key).second;
    }
    if (first) {
      both.arrive_and_wait();
    }
    return TransitionResponse{first ? Out::kBusy : Out::kCompleted, 0, {}, 0, req.job_id, {}};
  };
  Worker w(e.shared, e.resources());
  TransitionLane lane(e.shared, [&] { return e.resources(); });
  e.submit(w, lane, "a");
  e.submit(w, lane, "b");
  lane.close();
  lane.wait();
  e.drained(2);
  EXPECT_EQ(e.client.moves, 4);
  EXPECT_EQ(e.metrics.result_committed, 2U);
}

TEST(TransitionLane, FullQueueRacesSubmitAgainstCloseAndStop) {
  for (const std::string mode : {"close", "stop", "cancel", "drain"}) {
    LaneEnv e;
    Worker w(e.shared, e.resources());
    TransitionLane lane(e.shared, [&] { return e.resources(); });
    e.submit(w, lane, "a");
    e.active.wait();
    e.submit(w, lane, "b");
    std::latch ready(1);
    e.client.lookup = [&](const auto& req) {
      ready.count_down();
      return TransitionResponse{Out::kDiscovered, 0, e.client.object, 0, req.job_id, {}};
    };
    std::jthread sender([&](const std::stop_token& token) { e.submit(w, lane, "c", 1, token); });
    ready.wait();
    EXPECT_EQ(e.metrics.transition_lane_active, 1);
    EXPECT_EQ(e.metrics.transition_lane_queued, 1);
    EXPECT_EQ(e.inflight.size(), 3U);
    if (mode == "close") {
      lane.close();
    }
    if (mode == "stop") {
      lane.stop();
    }
    if (mode == "cancel") {
      sender.request_stop();
    }
    if (mode == "drain") {
      e.release.count_down();
    }
    sender.join();
    if (mode != "drain") {
      e.release.count_down();
    }
    lane.close();
    lane.wait();
    e.drained(3);
    EXPECT_EQ(e.done.at("63").drop_reason, mode == "drain" ? "" : "transition_lane_canceled");
    EXPECT_EQ(e.done.at("62").drop_reason, mode == "stop" ? "transition_lane_canceled" : "");
    EXPECT_EQ(e.holdoff.size(), 0U);
  }
}
}  // namespace
}  // namespace tiering::agent::test
