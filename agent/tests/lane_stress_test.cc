// SPDX-License-Identifier: LGPL-2.1-or-later
#include <gtest/gtest.h>

#include <atomic>
#include <barrier>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <random>
#include <set>
#include <span>
#include <string>
#include <thread>
#include <utility>

#include "tiering/agent/lane.h"
#include "tiering/agent/metrics.h"
#include "tiering/agent/worker.h"
#include "tiering/error.h"
#include "tiering/fake_pools.h"
#include "tiering/store.h"
#include "tiering/tiering_state.h"
#include "tiering/transition.h"
#include "worker_env.h"

namespace tiering::agent::test {
TEST(TransitionLane, SeededWorkersSurviveLostRepliesAndStop) {
  for (unsigned seed : {17U, 413U, 9527U}) {
    Env e;
    e.cfg.transition_lane_capacity = 2;
    e.cfg.transition_lane_size = 2;
    e.cfg.transition_max_attempts = 1;
    std::mutex mutex;
    std::set<std::int64_t> logged;
    std::set<std::string> active;
    std::atomic<int> jobs{}, faults{}, lost{};
    std::atomic<std::uint64_t> ids{};
    e.shared.emit = [&](const JobLog& l) {
      const std::scoped_lock lock(mutex);
      EXPECT_TRUE(logged.insert(l.day).second);
    };
    e.client.move = [&](const TransitionRequest& req) -> Result<TransitionResponse> {
      const auto& key = req.object.storage_key;
      {
        const std::scoped_lock lock(mutex);
        EXPECT_TRUE(active.insert(key).second);
      }
      auto raw = e.pools.get(FakePool::State, ".b1.0.0", key).value_or("");
      auto state = decode_tiering_state(std::as_bytes(std::span(raw)));
      if (state && state->pending) {
        EXPECT_EQ(Env::claim(*state).job_id, req.job_id);
      } else {
        ADD_FAILURE();
      }
      {
        const std::scoped_lock lock(mutex);
        EXPECT_EQ(active.erase(key), 1U);
      }
      if (e.client.moves % 5 == 0) {
        return fail(ErrorKind::kUnknownOutcome, "lost response");
      }
      return TransitionResponse{Out::kCompleted, 0, {}, 0, req.job_id, {}};
    };
    auto factory = [&] {
      auto r = e.resources();
      r.random = [&] { return ++ids; };
      auto& state = static_cast<FakeStore<StateStore>&>(*r.state);
      state.faults.set_hook(FakeOp::Swap, [&](auto, const FakeCall& call) -> Result<FakeAction> {
        auto prev = decode_tiering_state(std::as_bytes(std::span(call.expected)));
        auto next = decode_tiering_state(std::as_bytes(std::span(call.desired)));
        if (prev && next && prev->pending && next->pending) {
          EXPECT_EQ(Env::claim(*prev).job_id, Env::claim(*next).job_id);
        }
        if (next && next->pending && next->generation % 2 == 1) {
          ++lost;
          return FakeAction::LoseReply;
        }
        return FakeAction::Proceed;
      });
      state.faults.set_hook(FakeOp::Read, [&](auto n, const auto&) -> Result<FakeAction> {
        if (n % 13 == 0) {
          ++faults;
          return fail(ErrorKind::kTransient, "unavailable");
        }
        return FakeAction::Proceed;
      });
      return r;
    };
    for (int i = 0; i < 8; ++i) {
      e.pools.set(FakePool::Counter, ".b1.0.1.0", std::to_string(i), "1");
    }
    TransitionLane lane(e.shared, factory);
    std::barrier start(3);
    auto producer = [&](int id) {
      Worker w(e.shared, factory());
      std::mt19937 random(seed + static_cast<unsigned>(id));
      for (int i = 0; i < 300; ++i) {
        if (i == 150) {
          start.arrive_and_wait();
        }
        auto j = e.j;
        j.day = 100 + id * 300 + i;
        j.key = std::to_string(random() % 8);
        if (auto held = e.inflight.reserve(j)) {
          ++jobs;
          w.handle(std::move(*held), lane);
        }
      }
    };
    std::jthread a(producer, 0), b(producer, 1);
    start.arrive_and_wait();
    lane.stop();
    a.join();
    b.join();
    lane.wait();
    EXPECT_GT(lost, 0);
    EXPECT_GT(faults, 0);
    EXPECT_EQ(logged.size(), static_cast<std::size_t>(jobs.load()));
    EXPECT_EQ(e.metrics.jobs_done.load(), logged.size());
    EXPECT_TRUE(active.empty());
    EXPECT_EQ(e.inflight.size(), 0U);
  }
}
}  // namespace tiering::agent::test
