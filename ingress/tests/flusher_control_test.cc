// SPDX-License-Identifier: LGPL-2.1-or-later
#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "flusher_test_support.h"
#include "pipeline_test_support.h"
#include "tiering/bucket_control.h"
#include "tiering/clock.h"
#include "tiering/error.h"
#include "tiering/fake_clock.h"
#include "tiering/fake_pools.h"
#include "tiering/identity.h"
#include "tiering/ingress/config.h"
#include "tiering/ingress/control_cache.h"
#include "tiering/ingress/flusher.h"
#include "tiering/ingress/metrics.h"
#include "tiering/ingress/pipeline.h"
#include "tiering/rados_names.h"

namespace tiering::ingress {
namespace {

using namespace std::chrono_literals;
using test::Gate;
using test::kStart;
using test::make_config;
using test::ShortTempDir;
using test::WaitCounter;

TEST(Flusher, CorruptControlParksWorkerWithoutRetryOrWrites) {
  ShortTempDir tmp("cor");
  Config cfg = make_config(tmp, 1);
  cfg.ingress_id = 53;

  FakePools pools;
  auto ctrl_store = pools.control();
  auto cnt_store = pools.counter();
  auto sch_store = pools.schedule();
  auto* raw_ctrl = ctrl_store.get();
  auto* raw_cnt = cnt_store.get();
  auto* raw_sch = sch_store.get();

  raw_ctrl->faults.set_hook(FakeOp::Read, [](std::size_t, const FakeCall&) {
    return fail(ErrorKind::kInvalid, "missing required control field");
  });

  FakeClock clock(kStart);
  Metrics metrics;
  ControlCache cache(clock, metrics);
  std::vector<std::unique_ptr<BatchSink>> sinks;
  sinks.push_back(
      std::make_unique<Flusher>(0, cfg, *raw_ctrl, *raw_cnt, *raw_sch, cache, metrics, clock, 1));

  Gate parked;
  WaitCounter accepted;
  Gate waiting_workers;
  ManagerHooks hooks;
  hooks.on_event_accepted = [&](int) { accepted.bump(); };
  hooks.on_worker_parked = [&](int) { parked.open(); };
  hooks.on_stop_wait_workers = [&] { waiting_workers.open(); };
  hooks.post_cancel_grace = 2s;

  Manager mgr(cfg, std::move(sinks), metrics, clock, std::move(hooks));
  ASSERT_TRUE(mgr.start().has_value());
  ASSERT_TRUE(mgr.dispatch_event(test::make_event("obj-corrupt.txt", "b-inst", "b-name")));
  ASSERT_TRUE(accepted.wait_for(1, "event accepted"));
  clock.advance(cfg.flush_interval());
  ASSERT_TRUE(parked.wait("worker parked on corrupt control"));

  EXPECT_EQ(metrics.get_gauge(Metric::kParkedWorkers), 1);
  EXPECT_EQ(metrics.get_gauge(Metric::kReadyState), 0);
  EXPECT_EQ(metrics.get(Metric::kPermanentErrors), 2U);
  EXPECT_EQ(raw_ctrl->faults.calls(FakeOp::Read), 1U);
  EXPECT_EQ(raw_cnt->faults.calls(FakeOp::Swap), 0U);
  EXPECT_EQ(raw_sch->faults.calls(FakeOp::Insert), 0U);

  ShutdownResult res;
  std::jthread stopper([&] { res = mgr.stop(50ms); });
  ASSERT_TRUE(waiting_workers.wait("stop waiting"));
  clock.advance(50ms);
  stopper.join();
  EXPECT_TRUE(res.workers_joined);
  EXPECT_FALSE(res.drain_completed);
  EXPECT_EQ(metrics.get(Metric::kShutdownDroppedDelta), 1U);
  EXPECT_EQ(metrics.get_gauge(Metric::kParkedWorkers), 0);
}

TEST(Flusher, RepairNotFoundParksWorkerAndAccountsShutdownDrop) {
  ShortTempDir tmp("rnf");
  Config cfg = make_config(tmp, 1);
  cfg.ingress_id = 60;

  FakePools pools;
  const BucketId bucket{.tenant = "", .instance = "b-inst"};
  seed_active(pools, bucket, "name-old", 1, 1);

  auto ctrl_store = pools.control();
  auto cnt_store = pools.counter();
  auto sch_store = pools.schedule();
  auto* raw_ctrl = ctrl_store.get();
  auto* raw_cnt = cnt_store.get();
  auto* raw_sch = sch_store.get();

  raw_ctrl->faults.set_hook(FakeOp::Rename, [](std::size_t, const FakeCall&) {
    return fail(ErrorKind::kNotFound, "control vanished before repair");
  });

  FakeClock clock(kStart);
  Metrics metrics;
  ControlCache cache(clock, metrics);
  std::vector<std::unique_ptr<BatchSink>> sinks;
  sinks.push_back(
      std::make_unique<Flusher>(0, cfg, *raw_ctrl, *raw_cnt, *raw_sch, cache, metrics, clock, 1));

  Gate parked;
  WaitCounter accepted;
  Gate waiting_workers;
  ManagerHooks hooks;
  hooks.on_event_accepted = [&](int) { accepted.bump(); };
  hooks.on_worker_parked = [&](int) { parked.open(); };
  hooks.on_stop_wait_workers = [&] { waiting_workers.open(); };
  hooks.post_cancel_grace = 2s;

  Manager mgr(cfg, std::move(sinks), metrics, clock, std::move(hooks));
  ASSERT_TRUE(mgr.start().has_value());
  ASSERT_TRUE(mgr.dispatch_event(test::make_event("key1.txt", "b-inst", "name-new")));
  ASSERT_TRUE(accepted.wait_for(1, "event accepted"));
  clock.advance(cfg.flush_interval());
  ASSERT_TRUE(parked.wait("worker parked on repair ENOENT"));

  EXPECT_EQ(metrics.get_gauge(Metric::kParkedWorkers), 1);
  EXPECT_EQ(metrics.get_gauge(Metric::kReadyState), 0);
  // Matches Go: cache (1) + flusher (1) + flush worker park (1) = 3.
  EXPECT_EQ(metrics.get(Metric::kPermanentErrors), 3U);
  EXPECT_EQ(raw_cnt->faults.calls(FakeOp::Swap), 0U);

  ShutdownResult res;
  std::jthread stopper([&] { res = mgr.stop(50ms); });
  ASSERT_TRUE(waiting_workers.wait("stop waiting"));
  clock.advance(50ms);
  stopper.join();
  EXPECT_TRUE(res.workers_joined);
  EXPECT_EQ(metrics.get(Metric::kShutdownDroppedDelta), 1U);
  EXPECT_EQ(metrics.get_gauge(Metric::kParkedWorkers), 0);
}

TEST(Flusher, NameMismatchValidRepairFlushesSuccessfully) {
  ShortTempDir tmp("nmr");
  Config cfg = make_config(tmp, 1);
  cfg.ingress_id = 62;

  FakePools pools;
  const BucketId bucket{.tenant = "", .instance = "b-inst"};
  seed_active(pools, bucket, "b-stale-name", 1, 1);

  auto ctrl_store = pools.control();
  auto cnt_store = pools.counter();
  auto sch_store = pools.schedule();

  FakeClock clock(kStart);
  Metrics metrics;
  ControlCache cache(clock, metrics);
  std::vector<std::unique_ptr<BatchSink>> sinks;
  sinks.push_back(std::make_unique<Flusher>(0, cfg, *ctrl_store, *cnt_store, *sch_store, cache,
                                            metrics, clock, 1));

  WaitCounter accepted;
  ManagerHooks hooks;
  hooks.on_event_accepted = [&](int) { accepted.bump(); };

  Gate committed;
  sch_store->faults.set_hook(FakeOp::Insert, [&](std::size_t, const FakeCall&) {
    committed.open();
    return FakeAction::Proceed;
  });
  hooks.on_worker_parked = [&](int) { ADD_FAILURE() << "worker parked unexpectedly"; };
  Manager mgr(cfg, std::move(sinks), metrics, clock, std::move(hooks));
  ASSERT_TRUE(mgr.start().has_value());
  ASSERT_TRUE(mgr.dispatch_event(test::make_event("k-rep.txt", "b-inst", "b-authoritative-name")));
  ASSERT_TRUE(accepted.wait_for(1, "event accepted"));
  clock.advance(cfg.flush_interval());
  ASSERT_TRUE(committed.wait("counter committed"));
  EXPECT_EQ(metrics.get_gauge(Metric::kReadyState), 1);
  ASSERT_TRUE(mgr.stop(2s).state == ShutdownState::kClean);

  EXPECT_EQ(metrics.get(Metric::kCommittedCounterDelta), 1U);
  EXPECT_EQ(metrics.get_gauge(Metric::kParkedWorkers), 0);
  EXPECT_EQ(metrics.get(Metric::kPermanentErrors), 0U);
  EXPECT_EQ(pools.get(FakePool::Control, control_oid("", "b-inst"), kControlKeyBucketName),
            "b-authoritative-name");
}

TEST(Flusher, ReleasePreparedChunksCalledWhenWorkerUnparks) {
  ShortTempDir tmp("rpc");
  Config cfg = make_config(tmp, 1);
  cfg.ingress_id = 70;

  FakePools pools;
  const BucketId bucket{.tenant = "", .instance = "b-rpc"};
  seed_active(pools, bucket, "b-rpc", 1);

  auto ctrl_store = pools.control();
  auto cnt_store = pools.counter();
  auto sch_store = pools.schedule();
  cnt_store->faults.set_hook(FakeOp::Swap, [](std::size_t, const FakeCall&) {
    return fail(ErrorKind::kPermanent, "disk failed");
  });

  FakeClock clock(kStart);
  Metrics metrics;
  ControlCache cache(clock, metrics);
  std::vector<std::unique_ptr<BatchSink>> sinks;
  sinks.push_back(std::make_unique<Flusher>(0, cfg, *ctrl_store, *cnt_store, *sch_store, cache,
                                            metrics, clock, 1));

  Gate parked;
  WaitCounter accepted;
  Gate waiting_workers;
  ManagerHooks hooks;
  hooks.on_event_accepted = [&](int) { accepted.bump(); };
  hooks.on_worker_parked = [&](int) { parked.open(); };
  hooks.on_stop_wait_workers = [&] { waiting_workers.open(); };
  hooks.post_cancel_grace = 2s;

  Manager mgr(cfg, std::move(sinks), metrics, clock, std::move(hooks));
  ASSERT_TRUE(mgr.start().has_value());
  ASSERT_TRUE(mgr.dispatch_event(test::make_event("k.txt", "b-rpc", "b-rpc")));
  ASSERT_TRUE(accepted.wait_for(1, "event accepted"));
  clock.advance(cfg.flush_interval());
  ASSERT_TRUE(parked.wait("worker parked"));
  EXPECT_EQ(metrics.get_gauge(Metric::kPendingPreparedChunks), 1);

  ShutdownResult res;
  std::jthread stopper([&] { res = mgr.stop(50ms); });
  ASSERT_TRUE(waiting_workers.wait("stop waiting"));
  clock.advance(50ms);
  stopper.join();
  EXPECT_EQ(metrics.get_gauge(Metric::kPendingPreparedChunks), 0);
  EXPECT_EQ(metrics.get(Metric::kShutdownDroppedDelta), 1U);
}

}  // namespace
}  // namespace tiering::ingress
