// SPDX-License-Identifier: LGPL-2.1-or-later
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "pipeline_test_support.h"
#include "tiering/access_event.h"
#include "tiering/clock.h"
#include "tiering/error.h"
#include "tiering/fake_clock.h"
#include "tiering/ingress/config.h"
#include "tiering/ingress/metrics.h"
#include "tiering/ingress/pipeline.h"

namespace tiering::ingress {
namespace {

using namespace std::chrono_literals;
using test::assert_pipeline_conservation;
using test::assert_socket_conservation;
using test::FakeSink;
using test::Gate;
using test::kStart;
using test::kWaitTimeout;
using test::make_config;
using test::make_event;
using test::send_raw_packet;
using test::ShortTempDir;
using test::total_flushed;
using test::WaitCounter;

TEST(Pipeline, StopBeforeStartIsTerminalAndRejectsSubsequentStart) {
  ShortTempDir tmp("pre");
  Config cfg = make_config(tmp, 1);
  Metrics metrics;
  FakeClock clock(kStart);
  std::vector<std::unique_ptr<BatchSink>> sinks;
  sinks.push_back(std::make_unique<FakeSink>());

  Manager mgr(cfg, std::move(sinks), metrics, clock);
  const ShutdownResult first_stop = mgr.stop(2s);
  EXPECT_EQ(first_stop.state, ShutdownState::kClean);
  EXPECT_TRUE(first_stop.workers_joined);
  EXPECT_TRUE(first_stop.drain_completed);

  const auto start_res = mgr.start();
  ASSERT_FALSE(start_res.has_value());
  EXPECT_EQ(start_res.error().kind, ErrorKind::kConflict);

  const ShutdownResult second_stop = mgr.stop(2s);
  EXPECT_EQ(second_stop.state, ShutdownState::kClean);
}

TEST(Pipeline, ConcurrentStartAndStopLeavesReadyZeroAndJoinsCleanly) {
  ShortTempDir tmp("cst");
  constexpr int kRounds = 200;
  for (int round = 0; round < kRounds; ++round) {
    Config cfg = make_config(tmp, 2);
    Metrics metrics;
    FakeClock clock(kStart);
    std::vector<std::unique_ptr<BatchSink>> sinks;
    sinks.push_back(std::make_unique<FakeSink>());
    sinks.push_back(std::make_unique<FakeSink>());

    Manager mgr(cfg, std::move(sinks), metrics, clock);
    Gate go;
    Result<void> start_res;
    ShutdownResult stop_res;
    {
      std::jthread starter([&] {
        go.wait("concurrent start/stop gate");
        start_res = mgr.start();
      });
      std::jthread stopper([&] {
        go.wait("concurrent start/stop gate");
        stop_res = mgr.stop(2s);
      });
      go.open();
      starter.join();
      stopper.join();
    }

    EXPECT_EQ(metrics.get_gauge(Metric::kReadyState), 0) << "round " << round;
    EXPECT_TRUE(stop_res.workers_joined) << "round " << round;
    EXPECT_EQ(stop_res.state, ShutdownState::kClean) << "round " << round;
    if (!start_res) {
      EXPECT_EQ(start_res.error().kind, ErrorKind::kConflict) << "round " << round;
    }
  }
}

TEST(Pipeline, StartTwiceReturnsConflict) {
  ShortTempDir tmp("dup");
  Config cfg = make_config(tmp, 1);
  Metrics metrics;
  FakeClock clock(kStart);
  std::vector<std::unique_ptr<BatchSink>> sinks;
  sinks.push_back(std::make_unique<FakeSink>());

  Manager mgr(cfg, std::move(sinks), metrics, clock);
  ASSERT_TRUE(mgr.start().has_value());
  const auto second = mgr.start();
  ASSERT_FALSE(second.has_value());
  EXPECT_EQ(second.error().kind, ErrorKind::kConflict);
  EXPECT_EQ(mgr.stop(2s).state, ShutdownState::kClean);
}

TEST(Pipeline, ReceiverTimeoutReturnsWorkersStillActiveAndDestructorJoinsCleanly) {
  ShortTempDir tmp("rto");
  Config cfg = make_config(tmp, 1);
  Gate entered_packet_hook;
  Gate release_packet_hook;
  Gate waiting_receiver;

  Metrics metrics;
  FakeClock clock(kStart);
  std::vector<std::unique_ptr<BatchSink>> sinks;
  sinks.push_back(std::make_unique<FakeSink>());

  ManagerHooks hooks;
  hooks.on_packet_processed = [&] {
    entered_packet_hook.open();
    release_packet_hook.wait("release_packet_hook");
  };
  hooks.on_stop_wait_receiver = [&] { waiting_receiver.open(); };

  {
    Manager mgr(cfg, std::move(sinks), metrics, clock, std::move(hooks));
    ASSERT_TRUE(mgr.start().has_value());

    const auto pkt = encode_access_event(make_event("hold-receiver.txt"));
    ASSERT_TRUE(pkt.has_value());
    send_raw_packet(cfg.socket_path, *pkt);
    ASSERT_TRUE(entered_packet_hook.wait("receiver inside on_packet_processed"));

    ShutdownResult res;
    std::jthread stopper([&] { res = mgr.stop(50ms); });
    ASSERT_TRUE(waiting_receiver.wait("stop() waiting for receiver"));
    clock.advance(50ms);
    stopper.join();

    EXPECT_EQ(res.state, ShutdownState::kWorkersStillActive);
    EXPECT_FALSE(res.workers_joined);
    EXPECT_FALSE(res.drain_completed);
    if (!res.error) {
      FAIL() << "expected receiver timeout error";
    }
    EXPECT_NE(res.error.value().message.find("receiver"), std::string::npos);

    // A second stop() returns the cached timeout result.
    const ShutdownResult again = mgr.stop(5s);
    EXPECT_EQ(again.state, ShutdownState::kWorkersStillActive);

    // Release receiver before ~Manager(); destruction must join all workers without deadlocking.
    release_packet_hook.open();
  }
  // Event was dispatched before the receiver blocked in on_packet_processed, so final shutdown
  // accounting must place it in shutdown_dropped_delta.
  assert_socket_conservation(metrics.snapshot(), 0);
}

TEST(Pipeline, ConcurrentDatagramDeliveryConservesAllSubmittedEvents) {
  ShortTempDir tmp("con");
  Config cfg = make_config(tmp, 4);
  cfg.event_queue_capacity = 2048;

  WaitCounter packets;
  Metrics metrics;
  FakeClock clock(kStart);
  std::vector<FakeSink*> raw_sinks;
  std::vector<std::unique_ptr<BatchSink>> sinks;
  for (int i = 0; i < cfg.worker_shard_cnt; ++i) {
    auto s = std::make_unique<FakeSink>();
    raw_sinks.push_back(s.get());
    sinks.push_back(std::move(s));
  }

  ManagerHooks hooks;
  hooks.on_packet_processed = [&] { packets.bump(); };
  Manager mgr(cfg, std::move(sinks), metrics, clock, std::move(hooks));
  ASSERT_TRUE(mgr.start().has_value());

  constexpr std::size_t kSenders = 4;
  constexpr std::size_t kPerSender = 100;
  constexpr std::size_t kTotal = kSenders * kPerSender;
  {
    std::vector<std::jthread> senders;
    senders.reserve(kSenders);
    for (std::size_t s = 0; s < kSenders; ++s) {
      senders.emplace_back([&, s] {
        for (std::size_t i = 0; i < kPerSender; ++i) {
          const auto pkt = encode_access_event(
              make_event("sender-" + std::to_string(s) + "-obj-" + std::to_string(i % 5) + ".dat",
                         "concurrent-bucket-inst", "concurrent-bucket"));
          ASSERT_TRUE(pkt.has_value());
          send_raw_packet(cfg.socket_path, *pkt);
        }
      });
    }
  }

  ASSERT_TRUE(packets.wait_for(kTotal, "receiver to process all 400 datagrams"));
  const ShutdownResult res = mgr.stop(2s);
  EXPECT_EQ(res.state, ShutdownState::kClean);
  EXPECT_TRUE(res.workers_joined);
  EXPECT_TRUE(res.drain_completed);
  EXPECT_FALSE(res.error.has_value());

  const MetricsSnapshot snap = metrics.snapshot();
  EXPECT_EQ(snap.get(Metric::kReceivedPackets), kTotal);
  EXPECT_EQ(snap.get(Metric::kValidEvents), kTotal);
  EXPECT_EQ(total_flushed(raw_sinks), kTotal);
  assert_socket_conservation(snap, total_flushed(raw_sinks));
}

TEST(Pipeline, LateWorkerCompletionAccountsQueuedEventsOnDestruction) {
  ShortTempDir tmp("lat");
  Config cfg = make_config(tmp, 1);
  cfg.active_max_keys = 1;
  cfg.flush_queue_capacity = 1;
  cfg.retry_base_ms = 60'000;
  cfg.retry_max_ms = 60'000;
  cfg.handoff_max_elapsed_ms = 120'000;

  Gate entered_sink;
  Gate release_sink;
  Gate block_counter_on_k3;
  Gate release_counter;
  WaitCounter handoffs;
  Gate waiting_workers;
  Gate waiting_post_cancel;

  Metrics metrics;
  FakeClock clock(kStart);
  std::vector<std::unique_ptr<BatchSink>> sinks;
  sinks.push_back(
      std::make_unique<FakeSink>([&](DeltaBatch& batch, const std::stop_token&) -> Result<void> {
        entered_sink.open();
        release_sink.wait("release_sink");
        batch.clear();
        return {};
      }));

  std::atomic<int> accepted_count = 0;
  ManagerHooks hooks;
  hooks.post_cancel_grace = 50ms;
  hooks.on_event_accepted = [&](int) {
    if (++accepted_count == 3) {
      block_counter_on_k3.open();
      release_counter.wait("release_counter");
    }
  };
  hooks.on_handoff_success = [&](int) { handoffs.bump(); };
  hooks.on_stop_wait_workers = [&] { waiting_workers.open(); };
  hooks.on_stop_wait_post_cancel = [&] { waiting_post_cancel.open(); };

  {
    Manager mgr(cfg, std::move(sinks), metrics, clock, std::move(hooks));
    ASSERT_TRUE(mgr.start().has_value());

    ASSERT_TRUE(mgr.dispatch_event(make_event("k1")));
    ASSERT_TRUE(entered_sink.wait("sink to receive k1"));
    ASSERT_TRUE(handoffs.wait_for(1, "k1 handoff"));

    ASSERT_TRUE(mgr.dispatch_event(make_event("k2")));
    ASSERT_TRUE(handoffs.wait_for(2, "k2 handoff"));

    // Hold the counter worker after accepting k3 so k4 and k5 remain queued in `events` past
    // stop()'s deadlines.
    ASSERT_TRUE(mgr.dispatch_event(make_event("k3")));
    ASSERT_TRUE(block_counter_on_k3.wait("counter worker to accept k3"));

    ASSERT_TRUE(mgr.dispatch_event(make_event("k4")));
    ASSERT_TRUE(mgr.dispatch_event(make_event("k5")));

    ShutdownResult res;
    std::jthread stopper([&] { res = mgr.stop(50ms); });
    ASSERT_TRUE(waiting_workers.wait("stop() waiting for workers"));
    clock.advance(50ms);
    ASSERT_TRUE(waiting_post_cancel.wait("stop() waiting for post-cancel grace"));
    clock.advance(50ms);
    stopper.join();

    EXPECT_EQ(res.state, ShutdownState::kWorkersStillActive);
    EXPECT_FALSE(res.workers_joined);
    EXPECT_FALSE(res.drain_completed);

    // Concurrent/subsequent stop sees cached result.
    EXPECT_EQ(mgr.stop(5s).state, ShutdownState::kWorkersStillActive);

    release_counter.open();
    release_sink.open();
  }

  // k1 was committed (cleared by sink); k2..k5 must all be accounted in shutdown_dropped_delta.
  const MetricsSnapshot snap = metrics.snapshot();
  EXPECT_EQ(snap.get(Metric::kActiveLimitDrop), 0U);
  EXPECT_EQ(snap.get(Metric::kShutdownDroppedDelta), 4U);
  assert_pipeline_conservation(snap, 1);
}

TEST(Pipeline, ReturnsIncompleteWhenDrainDeadlineExpiresAndCancelUnblocks) {
  ShortTempDir tmp("inc");
  Config cfg = make_config(tmp, 1);

  Gate entered_sink;
  WaitCounter accepted;
  Gate waiting_workers;
  Metrics metrics;
  FakeClock clock(kStart);
  std::vector<std::unique_ptr<BatchSink>> sinks;
  sinks.push_back(
      std::make_unique<FakeSink>([&](DeltaBatch&, std::stop_token stop) -> Result<void> {
        entered_sink.open();
        std::mutex mu;
        std::condition_variable_any cv;
        std::unique_lock lock(mu);
        cv.wait(lock, std::move(stop), [] { return false; });
        return fail(ErrorKind::kCancelled, "cancelled");
      }));

  ManagerHooks hooks;
  hooks.post_cancel_grace = 2s;
  hooks.on_event_accepted = [&](int) { accepted.bump(); };
  hooks.on_stop_wait_workers = [&] { waiting_workers.open(); };
  Manager mgr(cfg, std::move(sinks), metrics, clock, std::move(hooks));
  ASSERT_TRUE(mgr.start().has_value());

  ASSERT_TRUE(mgr.dispatch_event(make_event("slow.txt")));
  ASSERT_TRUE(accepted.wait_for(1, "counter worker to accept slow.txt"));
  clock.advance(cfg.flush_interval());
  ASSERT_TRUE(entered_sink.wait("sink to receive slow.txt"));

  ShutdownResult res;
  std::jthread stopper([&] { res = mgr.stop(50ms); });
  ASSERT_TRUE(waiting_workers.wait("stop() waiting for workers"));
  clock.advance(50ms);
  stopper.join();

  EXPECT_EQ(res.state, ShutdownState::kIncomplete);
  EXPECT_TRUE(res.workers_joined);
  EXPECT_FALSE(res.drain_completed);
  EXPECT_TRUE(res.error.has_value());
  EXPECT_EQ(metrics.get(Metric::kShutdownIncomplete), 1U);
  assert_pipeline_conservation(metrics.snapshot(), 0);
}

TEST(Pipeline, StopIsConcurrentSafeAndIdempotent) {
  ShortTempDir tmp("stp");
  Config cfg = make_config(tmp, 2);

  Metrics metrics;
  FakeClock clock(kStart);
  std::vector<std::unique_ptr<BatchSink>> sinks;
  sinks.push_back(std::make_unique<FakeSink>());
  sinks.push_back(std::make_unique<FakeSink>());

  Manager mgr(cfg, std::move(sinks), metrics, clock);
  ASSERT_TRUE(mgr.start().has_value());

  constexpr int kCallers = 5;
  std::vector<ShutdownResult> results(kCallers);
  Gate start_gate;
  std::atomic<int> ready = 0;
  {
    std::vector<std::jthread> callers;
    callers.reserve(kCallers);
    for (int i = 0; i < kCallers; ++i) {
      callers.emplace_back([&, i] {
        ++ready;
        start_gate.wait("concurrent stop start gate");
        results[static_cast<std::size_t>(i)] = mgr.stop(2s);
      });
    }
    const auto limit = std::chrono::steady_clock::now() + kWaitTimeout;
    while (ready.load() < kCallers && std::chrono::steady_clock::now() < limit) {
      std::this_thread::yield();
    }
    ASSERT_EQ(ready.load(), kCallers);
    start_gate.open();
  }

  for (const auto& res : results) {
    EXPECT_EQ(res.state, ShutdownState::kClean);
    EXPECT_TRUE(res.workers_joined);
    EXPECT_TRUE(res.drain_completed);
    EXPECT_FALSE(res.error.has_value());
  }
}

TEST(Pipeline, SamplesNonzeroAndDrainedEventAndFlushQueueDepths) {
  ShortTempDir tmp("met");
  Config cfg = make_config(tmp, 1);
  cfg.active_max_keys = 1;
  cfg.flush_queue_capacity = 2;
  cfg.event_queue_capacity = 4;

  Gate entered_sink;
  Gate release_sink;
  Gate block_counter_on_k3;
  Gate release_counter;
  WaitCounter handoffs;
  WaitCounter flushed_batches;

  Metrics metrics;
  FakeClock clock(kStart);
  std::atomic<std::uint64_t> flushed = 0;
  std::vector<std::unique_ptr<BatchSink>> sinks;
  sinks.push_back(
      std::make_unique<FakeSink>([&](DeltaBatch& batch, const std::stop_token&) -> Result<void> {
        entered_sink.open();
        release_sink.wait("release_sink");
        for (const auto& [id, entry] : batch) {
          (void)id;
          flushed += static_cast<std::uint64_t>(entry.count);
        }
        batch.clear();
        flushed_batches.bump();
        return {};
      }));

  std::atomic<int> accepted_count = 0;
  ManagerHooks hooks;
  hooks.on_handoff_success = [&](int) { handoffs.bump(); };
  hooks.on_event_accepted = [&](int) {
    if (++accepted_count == 3) {
      block_counter_on_k3.open();
      release_counter.wait("release_counter");
    }
  };

  Manager mgr(cfg, std::move(sinks), metrics, clock, std::move(hooks));
  ASSERT_TRUE(mgr.start().has_value());

  // k1 enters sink and blocks; k2 fills flush_queue (depth 1).
  ASSERT_TRUE(mgr.dispatch_event(make_event("k1")));
  ASSERT_TRUE(entered_sink.wait("sink to receive k1"));
  ASSERT_TRUE(handoffs.wait_for(1, "k1 handoff"));
  ASSERT_TRUE(mgr.dispatch_event(make_event("k2")));
  ASSERT_TRUE(handoffs.wait_for(2, "k2 handoff"));

  // k3 blocks the counter worker inside on_event_accepted; k4 remains in events (depth 1).
  ASSERT_TRUE(mgr.dispatch_event(make_event("k3")));
  ASSERT_TRUE(block_counter_on_k3.wait("counter worker to accept k3"));
  ASSERT_TRUE(mgr.dispatch_event(make_event("k4")));

  mgr.update_pipeline_metrics();
  EXPECT_EQ(metrics.get_gauge(Metric::kEventQueueDepth), 1);
  EXPECT_EQ(metrics.get_gauge(Metric::kFrozenQueueDepth), 1);

  release_sink.open();
  ASSERT_TRUE(flushed_batches.wait_for(2, "k1 and k2 flushed"));
  release_counter.open();
  ASSERT_EQ(mgr.stop(2s).state, ShutdownState::kClean);
  mgr.update_pipeline_metrics();
  EXPECT_EQ(metrics.get_gauge(Metric::kEventQueueDepth), 0);
  EXPECT_EQ(metrics.get_gauge(Metric::kFrozenQueueDepth), 0);
  assert_pipeline_conservation(metrics.snapshot(), flushed.load());
}

TEST(Pipeline, AccountsPendingActiveDeltasOnExternalStop) {
  ShortTempDir tmp("ext");
  Config cfg = make_config(tmp, 1);

  WaitCounter accepted;
  Metrics metrics;
  FakeClock clock(kStart);
  std::vector<std::unique_ptr<BatchSink>> sinks;
  sinks.push_back(std::make_unique<FakeSink>());

  ManagerHooks hooks;
  hooks.on_event_accepted = [&](int) { accepted.bump(); };

  Manager mgr(cfg, std::move(sinks), metrics, clock, std::move(hooks));
  std::stop_source worker_stop;
  ASSERT_TRUE(mgr.start(worker_stop.get_token()).has_value());

  for (int i = 0; i < 5; ++i) {
    ASSERT_TRUE(mgr.dispatch_event(make_event("obj-" + std::to_string(i) + ".txt")));
  }
  ASSERT_TRUE(accepted.wait_for(5, "counter worker to accept 5 events"));

  worker_stop.request_stop();
  const ShutdownResult res = mgr.stop(2s);
  EXPECT_TRUE(res.workers_joined);

  const MetricsSnapshot snap = metrics.snapshot();
  EXPECT_EQ(snap.get(Metric::kShutdownDroppedDelta), 5U);
  assert_pipeline_conservation(snap, 0);
}

TEST(Pipeline, ParkedWorkerOverridesStartupReadiness) {
  ShortTempDir tmp("rdy");
  Config cfg = make_config(tmp, 1);
  cfg.active_max_keys = 1;

  Gate parked;
  Gate waiting_workers;
  Metrics metrics;
  FakeClock clock(kStart);
  std::vector<std::unique_ptr<BatchSink>> sinks;
  sinks.push_back(
      std::make_unique<FakeSink>([](DeltaBatch&, const std::stop_token&) -> Result<void> {
        return fail(ErrorKind::kPermanent, "immediate failure", 0, "read");
      }));

  ManagerHooks hooks;
  hooks.on_worker_parked = [&](int) { parked.open(); };
  hooks.on_stop_wait_workers = [&] { waiting_workers.open(); };
  hooks.post_cancel_grace = 2s;

  // Dispatching before start() lets the worker hit the permanent error immediately on startup.
  Manager mgr(cfg, std::move(sinks), metrics, clock, std::move(hooks));
  ASSERT_TRUE(mgr.dispatch_event(make_event("early.txt")));
  ASSERT_TRUE(mgr.start().has_value());
  ASSERT_TRUE(parked.wait("worker to park on immediate failure"));

  EXPECT_EQ(metrics.get_gauge(Metric::kReadyState), 0);
  EXPECT_EQ(metrics.get_gauge(Metric::kParkedWorkers), 1);

  ShutdownResult res;
  std::jthread stopper([&] { res = mgr.stop(50ms); });
  ASSERT_TRUE(waiting_workers.wait("stop() waiting for parked worker"));
  clock.advance(50ms);
  stopper.join();
  EXPECT_EQ(res.state, ShutdownState::kIncomplete);
  EXPECT_EQ(metrics.get_gauge(Metric::kReadyState), 0);
  assert_pipeline_conservation(metrics.snapshot(), 0);
}

}  // namespace
}  // namespace tiering::ingress
