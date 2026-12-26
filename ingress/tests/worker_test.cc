// SPDX-License-Identifier: LGPL-2.1-or-later
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "pipeline_test_support.h"
#include "tiering/clock.h"
#include "tiering/error.h"
#include "tiering/fake_clock.h"
#include "tiering/identity.h"
#include "tiering/ingress/config.h"
#include "tiering/ingress/metrics.h"
#include "tiering/ingress/pipeline.h"

namespace tiering::ingress {
namespace {

using namespace std::chrono_literals;
using test::assert_pipeline_conservation;
using test::FakeSink;
using test::Gate;
using test::kStart;
using test::make_config;
using test::make_event;
using test::ShortTempDir;
using test::WaitCounter;

TEST(Pipeline, DropsNewKeysAtActiveKeyLimit) {
  ShortTempDir tmp("lim");
  Config cfg = make_config(tmp, 1);
  cfg.active_max_keys = 1;
  cfg.flush_queue_capacity = 1;
  cfg.handoff_max_attempts = 5;
  cfg.handoff_max_elapsed_ms = 60'000;
  cfg.retry_base_ms = 1000;
  cfg.retry_max_ms = 1000;

  Gate entered_sink;
  Gate release_sink;
  WaitCounter handoffs;
  WaitCounter flushed_batches;
  WaitCounter retry_scheduled;
  WaitCounter dropped_limit;

  Metrics metrics;
  FakeClock clock(kStart);
  std::atomic<std::uint64_t> flushed = 0;
  std::vector<std::unique_ptr<BatchSink>> sinks;
  sinks.push_back(
      std::make_unique<FakeSink>([&](DeltaBatch& batch, const std::stop_token&) -> Result<void> {
        if (batch.contains(ObjectId{.bucket = {"", "b-inst"}, .storage_key = "k1"})) {
          entered_sink.open();
          release_sink.wait("release_sink");
        }
        for (const auto& [id, entry] : batch) {
          (void)id;
          flushed += static_cast<std::uint64_t>(entry.count);
        }
        batch.clear();
        flushed_batches.bump();
        return {};
      }));

  ManagerHooks hooks;
  hooks.on_handoff_success = [&](int) { handoffs.bump(); };
  hooks.on_handoff_retry_scheduled = [&](int, SteadyTime, int) { retry_scheduled.bump(); };
  hooks.on_event_dropped_limit = [&](int) { dropped_limit.bump(); };

  Manager mgr(cfg, std::move(sinks), metrics, clock, std::move(hooks));
  ASSERT_TRUE(mgr.start().has_value());

  ASSERT_TRUE(mgr.dispatch_event(make_event("k1")));
  ASSERT_TRUE(entered_sink.wait("sink to receive k1"));
  ASSERT_TRUE(handoffs.wait_for(1, "k1 handoff"));

  ASSERT_TRUE(mgr.dispatch_event(make_event("k2")));
  ASSERT_TRUE(handoffs.wait_for(2, "k2 handoff"));

  ASSERT_TRUE(mgr.dispatch_event(make_event("k3")));
  ASSERT_TRUE(retry_scheduled.wait_for(1, "k3 handoff retry scheduled"));

  ASSERT_TRUE(mgr.dispatch_event(make_event("k4")));
  ASSERT_TRUE(dropped_limit.wait_for(1, "k4 dropped at active_max_keys limit"));
  EXPECT_EQ(metrics.get(Metric::kActiveLimitDrop), 1U);

  release_sink.open();
  ASSERT_TRUE(flushed_batches.wait_for(2, "k1 and k2 flushed"));
  clock.advance(cfg.retry_max());
  EXPECT_EQ(mgr.stop(2s).state, ShutdownState::kClean);
  assert_pipeline_conservation(metrics.snapshot(), flushed.load());
}

TEST(Pipeline, DropsNewKeysAtActiveIdentityByteLimitWithAmpleKeyCapacity) {
  ShortTempDir tmp("byt");
  Config cfg = make_config(tmp, 1);
  cfg.max_identity_bytes = 32;
  cfg.active_max_keys = 100;
  cfg.active_max_identity_bytes = 48;
  cfg.flush_queue_capacity = 1;
  cfg.retry_base_ms = 60'000;
  cfg.retry_max_ms = 60'000;
  cfg.handoff_max_elapsed_ms = 120'000;

  Gate entered_sink;
  Gate release_sink;
  WaitCounter handoffs;
  WaitCounter flushed_batches;
  WaitCounter retry_scheduled;
  WaitCounter dropped_limit;

  Metrics metrics;
  FakeClock clock(kStart);
  std::atomic<std::uint64_t> flushed = 0;
  std::vector<std::unique_ptr<BatchSink>> sinks;
  sinks.push_back(
      std::make_unique<FakeSink>([&](DeltaBatch& batch, const std::stop_token&) -> Result<void> {
        if (batch.contains(ObjectId{.bucket = {"", "b"}, .storage_key = std::string(30, 'a')})) {
          entered_sink.open();
          release_sink.wait("release_sink");
        }
        for (const auto& [id, entry] : batch) {
          (void)id;
          flushed += static_cast<std::uint64_t>(entry.count);
        }
        batch.clear();
        flushed_batches.bump();
        return {};
      }));

  ManagerHooks hooks;
  hooks.on_handoff_success = [&](int) { handoffs.bump(); };
  hooks.on_handoff_retry_scheduled = [&](int, SteadyTime, int) { retry_scheduled.bump(); };
  hooks.on_event_dropped_limit = [&](int) { dropped_limit.bump(); };

  Manager mgr(cfg, std::move(sinks), metrics, clock, std::move(hooks));
  ASSERT_TRUE(mgr.start().has_value());

  // Each identity is 1 ("b") + 1 ("b") + 30 = 32 bytes; 2 entries (64 bytes) exceed 48 bytes.
  // 'a' enters active; 'b' hands off 'a' to the sink and enters active.
  ASSERT_TRUE(mgr.dispatch_event(make_event(std::string(30, 'a'), "b", "b")));
  ASSERT_TRUE(mgr.dispatch_event(make_event(std::string(30, 'b'), "b", "b")));
  ASSERT_TRUE(entered_sink.wait("sink to receive batch 1"));
  ASSERT_TRUE(handoffs.wait_for(1, "batch 1 handoff"));

  // 'c' hands off 'b' to fill flush_queue and enters active.
  ASSERT_TRUE(mgr.dispatch_event(make_event(std::string(30, 'c'), "b", "b")));
  ASSERT_TRUE(handoffs.wait_for(2, "batch 2 handoff"));

  // 'd' exceeds the 48-byte limit while flush_queue is full, triggering retry and
  // active_limit_drop while active.size() == 1 << active_max_keys (100).
  ASSERT_TRUE(mgr.dispatch_event(make_event(std::string(30, 'd'), "b", "b")));
  ASSERT_TRUE(retry_scheduled.wait_for(1, "batch 3 retry scheduled"));
  ASSERT_TRUE(dropped_limit.wait_for(1, "dropped at byte limit"));
  EXPECT_EQ(metrics.get(Metric::kActiveLimitDrop), 1U);
  EXPECT_EQ(metrics.get_gauge(Metric::kActiveKeys), 1);

  release_sink.open();
  ASSERT_TRUE(flushed_batches.wait_for(2, "batches 1 and 2 flushed"));
  clock.advance(cfg.retry_max());
  EXPECT_EQ(mgr.stop(2s).state, ShutdownState::kClean);
  assert_pipeline_conservation(metrics.snapshot(), flushed.load());
}

TEST(Pipeline, RetriesHandoffWithinBudgetAndDropsSummedDeltaOnExhaustion) {
  ShortTempDir tmp("rty");
  Config cfg = make_config(tmp, 1);
  cfg.flush_queue_capacity = 1;
  cfg.handoff_max_attempts = 3;
  cfg.handoff_max_elapsed_ms = 100;
  cfg.retry_base_ms = 5;
  cfg.retry_max_ms = 10;

  Gate entered_sink;
  Gate release_sink;
  WaitCounter accepted;
  WaitCounter handoffs;
  WaitCounter retries;
  Gate exhausted;

  std::mutex deadline_mu;
  SteadyTime latest_deadline{};

  Metrics metrics;
  FakeClock clock(kStart);
  std::atomic<std::uint64_t> flushed = 0;
  std::vector<std::unique_ptr<BatchSink>> sinks;
  sinks.push_back(
      std::make_unique<FakeSink>([&](DeltaBatch& batch, const std::stop_token&) -> Result<void> {
        if (batch.contains(ObjectId{.bucket = {"", "b-h-inst"}, .storage_key = "first.txt"})) {
          entered_sink.open();
          release_sink.wait("release_sink");
        }
        for (const auto& [id, entry] : batch) {
          (void)id;
          flushed += static_cast<std::uint64_t>(entry.count);
        }
        batch.clear();
        return {};
      }));

  ManagerHooks hooks;
  hooks.rng_seed = [](int) { return std::uint64_t{1}; };
  hooks.on_event_accepted = [&](int) { accepted.bump(); };
  hooks.on_handoff_success = [&](int) { handoffs.bump(); };
  hooks.on_handoff_retry_scheduled = [&](int, SteadyTime deadline, int) {
    {
      const std::scoped_lock lock(deadline_mu);
      latest_deadline = deadline;
    }
    retries.bump();
  };
  hooks.on_handoff_exhausted = [&](int) { exhausted.open(); };

  Manager mgr(cfg, std::move(sinks), metrics, clock, std::move(hooks));
  ASSERT_TRUE(mgr.start().has_value());

  // Batch 1 enters sink and blocks.
  ASSERT_TRUE(mgr.dispatch_event(make_event("first.txt", "b-h-inst", "b-h")));
  ASSERT_TRUE(accepted.wait_for(1, "counter worker to accept first.txt"));
  clock.advance(cfg.flush_interval());
  ASSERT_TRUE(entered_sink.wait("sink to receive first.txt"));
  ASSERT_TRUE(handoffs.wait_for(1, "first.txt handoff"));

  // Batch 2 fills flush_queue (capacity 1).
  ASSERT_TRUE(mgr.dispatch_event(make_event("second.txt", "b-h-inst", "b-h")));
  ASSERT_TRUE(accepted.wait_for(2, "counter worker to accept second.txt"));
  clock.advance(cfg.flush_interval());
  ASSERT_TRUE(handoffs.wait_for(2, "second.txt handoff"));

  // Batch 3 accumulates 5 events across 2 keys (3 for key-a, 2 for key-b) so exhaustion must
  // record the summed delta (5), not the key count (2).
  for (int i = 0; i < 3; ++i) {
    ASSERT_TRUE(mgr.dispatch_event(make_event("key-a.txt", "b-h-inst", "b-h")));
  }
  for (int i = 0; i < 2; ++i) {
    ASSERT_TRUE(mgr.dispatch_event(make_event("key-b.txt", "b-h-inst", "b-h")));
  }
  ASSERT_TRUE(accepted.wait_for(7, "counter worker to accept 5 events in batch 3"));
  clock.advance(cfg.flush_interval());

  for (std::size_t expected = 1; expected <= 2; ++expected) {
    ASSERT_TRUE(retries.wait_for(expected, "handoff retry scheduled"));
    SteadyTime target{};
    {
      const std::scoped_lock lock(deadline_mu);
      target = latest_deadline;
    }
    const SteadyTime now = clock.steady_now();
    if (target > now) {
      clock.advance(target - now);
    }
  }

  ASSERT_TRUE(exhausted.wait("handoff budget exhausted"));

  EXPECT_EQ(metrics.get(Metric::kHandoffRetryAttempts), 5U);
  EXPECT_EQ(metrics.get(Metric::kHandoffRetryExhausted), 1U);
  EXPECT_EQ(metrics.get(Metric::kDroppedDeltaHandoff), 5U);
  EXPECT_EQ(metrics.get_gauge(Metric::kActiveKeys), 0);
  EXPECT_EQ(metrics.get_gauge(Metric::kActiveIdentityBytes), 0);

  release_sink.open();
  EXPECT_EQ(mgr.stop(2s).state, ShutdownState::kClean);
  assert_pipeline_conservation(metrics.snapshot(), flushed.load());
}

TEST(Pipeline, ParksOnPermanentErrorAndDropsPendingAndQueued) {
  ShortTempDir tmp("prk");
  Config cfg = make_config(tmp, 1);
  cfg.flush_queue_capacity = 4;

  std::mutex log_mu;
  std::vector<std::string> logs;
  Gate parked;
  WaitCounter accepted;
  WaitCounter handoffs;
  Gate waiting_workers;

  Metrics metrics;
  FakeClock clock(kStart);
  std::vector<std::unique_ptr<BatchSink>> sinks;
  auto sink = std::make_unique<FakeSink>([](DeltaBatch&, const std::stop_token&) -> Result<void> {
    return fail(ErrorKind::kPermanent, "permanent disk error");
  });
  const FakeSink* raw_sink = sink.get();
  sinks.push_back(std::move(sink));

  ManagerHooks hooks;
  hooks.log = [&](std::string_view msg) {
    const std::scoped_lock lock(log_mu);
    logs.emplace_back(msg);
  };
  hooks.on_event_accepted = [&](int) { accepted.bump(); };
  hooks.on_worker_parked = [&](int) { parked.open(); };
  hooks.on_handoff_success = [&](int) { handoffs.bump(); };
  hooks.on_stop_wait_workers = [&] { waiting_workers.open(); };
  hooks.post_cancel_grace = 2s;

  Manager mgr(cfg, std::move(sinks), metrics, clock, std::move(hooks));
  ASSERT_TRUE(mgr.start().has_value());

  for (int i = 0; i < 7; ++i) {
    ASSERT_TRUE(mgr.dispatch_event(make_event("k1-" + std::to_string(i) + ".txt")));
  }
  ASSERT_TRUE(accepted.wait_for(7, "counter worker to accept batch 1"));
  clock.advance(cfg.flush_interval());
  ASSERT_TRUE(parked.wait("worker to park on permanent error"));

  EXPECT_EQ(metrics.get_gauge(Metric::kParkedWorkers), 1);
  EXPECT_EQ(metrics.get_gauge(Metric::kReadyState), 0);
  EXPECT_EQ(raw_sink->calls(), 1U);

  for (int i = 0; i < 7; ++i) {
    ASSERT_TRUE(mgr.dispatch_event(make_event("k2-" + std::to_string(i) + ".txt")));
  }
  ASSERT_TRUE(accepted.wait_for(14, "counter worker to accept batch 2"));
  clock.advance(cfg.flush_interval());
  ASSERT_TRUE(handoffs.wait_for(2, "batch 2 handoff to flush queue"));
  mgr.update_pipeline_metrics();
  EXPECT_EQ(metrics.get_gauge(Metric::kFrozenQueueDepth), 1);

  ShutdownResult res;
  std::jthread stopper([&] { res = mgr.stop(50ms); });
  ASSERT_TRUE(waiting_workers.wait("stop() waiting for parked worker"));
  clock.advance(50ms);
  stopper.join();

  EXPECT_EQ(res.state, ShutdownState::kIncomplete);
  EXPECT_TRUE(res.workers_joined);
  EXPECT_FALSE(res.drain_completed);

  const MetricsSnapshot snap = metrics.snapshot();
  EXPECT_EQ(snap.get(Metric::kShutdownDroppedDelta), 14U);
  EXPECT_EQ(snap.get_gauge(Metric::kParkedWorkers), 0);
  EXPECT_EQ(snap.get_gauge(Metric::kReadyState), 0);
  EXPECT_EQ(snap.get(Metric::kPermanentErrors), 1U);
  EXPECT_EQ(raw_sink->calls(), 1U);
  ASSERT_EQ(logs.size(), 1U);
  EXPECT_EQ(logs[0],
            "worker parked: worker=0 phase=flush class=permanent cause=permanent disk "
            "error action=await_shutdown_restart");
  assert_pipeline_conservation(snap, 0);
}

TEST(Pipeline, AccountsOnlyUnwrittenDeltaWhenSinkPartiallyCommits) {
  ShortTempDir tmp("prt");
  Config cfg = make_config(tmp, 1);

  Gate parked;
  WaitCounter accepted;
  Gate waiting_workers;
  std::atomic<std::uint64_t> flushed = 0;
  Metrics metrics;
  FakeClock clock(kStart);
  std::vector<std::unique_ptr<BatchSink>> sinks;
  sinks.push_back(
      std::make_unique<FakeSink>([&](DeltaBatch& batch, const std::stop_token&) -> Result<void> {
        for (int i = 0; i < 2 && !batch.empty(); ++i) {
          flushed += static_cast<std::uint64_t>(batch.begin()->second.count);
          batch.erase(batch.begin());
        }
        return fail(ErrorKind::kPermanent, "second chunk failed", 0, "read");
      }));

  ManagerHooks hooks;
  hooks.on_event_accepted = [&](int) { accepted.bump(); };
  hooks.on_worker_parked = [&](int) { parked.open(); };
  hooks.on_stop_wait_workers = [&] { waiting_workers.open(); };
  hooks.post_cancel_grace = 2s;

  Manager mgr(cfg, std::move(sinks), metrics, clock, std::move(hooks));
  ASSERT_TRUE(mgr.start().has_value());

  for (int i = 0; i < 4; ++i) {
    ASSERT_TRUE(mgr.dispatch_event(make_event("chunk-key-" + std::to_string(i) + ".txt")));
  }
  ASSERT_TRUE(accepted.wait_for(4, "counter worker to accept 4 keys"));
  clock.advance(cfg.flush_interval());
  ASSERT_TRUE(parked.wait("worker to park on partial commit error"));

  ShutdownResult res;
  std::jthread stopper([&] { res = mgr.stop(50ms); });
  ASSERT_TRUE(waiting_workers.wait("stop() waiting for parked worker"));
  clock.advance(50ms);
  stopper.join();

  EXPECT_EQ(res.state, ShutdownState::kIncomplete);
  EXPECT_TRUE(res.workers_joined);
  EXPECT_FALSE(res.drain_completed);

  const MetricsSnapshot snap = metrics.snapshot();
  EXPECT_EQ(flushed.load(), 2U);
  EXPECT_EQ(snap.get(Metric::kShutdownDroppedDelta), 2U);
  assert_pipeline_conservation(snap, flushed.load());
}

TEST(Pipeline, ParksOnUnknownOutcomeSeparatingUnresolvedFromShutdownDropped) {
  ShortTempDir tmp("unk");
  Config cfg = make_config(tmp, 1);
  cfg.flush_queue_capacity = 2;

  std::mutex log_mu;
  std::vector<std::string> logs;
  Gate parked;
  WaitCounter accepted;
  WaitCounter handoffs;
  Gate waiting_workers;

  Metrics metrics;
  FakeClock clock(kStart);
  std::vector<std::unique_ptr<BatchSink>> sinks;
  sinks.push_back(
      std::make_unique<FakeSink>([&](DeltaBatch& batch, const std::stop_token&) -> Result<void> {
        // Account for the uncertain entry in unresolved_delta and remove it from batch so the
        // pipeline only charges confirmed unwritten batches to shutdown_dropped_delta.
        for (const auto& [id, entry] : batch) {
          (void)id;
          metrics.add(Metric::kUnresolvedDelta, static_cast<std::uint64_t>(entry.count));
        }
        batch.clear();
        return fail(ErrorKind::kUnknownOutcome, "timeout after write", 0, "set");
      }));

  ManagerHooks hooks;
  hooks.log = [&](std::string_view msg) {
    const std::scoped_lock lock(log_mu);
    logs.emplace_back(msg);
  };
  hooks.on_event_accepted = [&](int) { accepted.bump(); };
  hooks.on_handoff_success = [&](int) { handoffs.bump(); };
  hooks.on_worker_parked = [&](int) { parked.open(); };
  hooks.on_stop_wait_workers = [&] { waiting_workers.open(); };
  hooks.post_cancel_grace = 2s;

  Manager mgr(cfg, std::move(sinks), metrics, clock, std::move(hooks));
  ASSERT_TRUE(mgr.start().has_value());

  ASSERT_TRUE(mgr.dispatch_event(make_event("unk.txt")));
  ASSERT_TRUE(accepted.wait_for(1, "counter worker to accept unk.txt"));
  clock.advance(cfg.flush_interval());
  ASSERT_TRUE(parked.wait("worker to park on unknown outcome error"));

  // Enqueue a second confirmed-unwritten batch while the flush worker is parked.
  ASSERT_TRUE(mgr.dispatch_event(make_event("q1.txt")));
  ASSERT_TRUE(mgr.dispatch_event(make_event("q2.txt")));
  ASSERT_TRUE(accepted.wait_for(3, "counter worker to accept queued batch"));
  clock.advance(cfg.flush_interval());
  ASSERT_TRUE(handoffs.wait_for(2, "queued batch handoff"));

  ShutdownResult res;
  std::jthread stopper([&] { res = mgr.stop(50ms); });
  ASSERT_TRUE(waiting_workers.wait("stop() waiting for parked worker"));
  clock.advance(50ms);
  stopper.join();

  EXPECT_EQ(res.state, ShutdownState::kIncomplete);
  ASSERT_EQ(logs.size(), 1U);
  EXPECT_EQ(logs[0],
            "worker parked: worker=0 phase=set class=unknown_outcome cause=timeout after "
            "write action=await_shutdown_restart");
  EXPECT_EQ(metrics.get_gauge(Metric::kReadyState), 0);
  EXPECT_EQ(metrics.get(Metric::kUnresolvedDelta), 1U);
  EXPECT_EQ(metrics.get(Metric::kShutdownDroppedDelta), 2U);
  assert_pipeline_conservation(metrics.snapshot(), 0);
}

TEST(Pipeline, ParksOnUnclassifiedAndSinkCancelledErrorsWhenStopTokenIsLive) {
  for (const ErrorKind kind : {ErrorKind::kInvalid, ErrorKind::kCancelled}) {
    ShortTempDir tmp(kind == ErrorKind::kInvalid ? "unc" : "can");
    Config cfg = make_config(tmp, 1);

    std::mutex log_mu;
    std::vector<std::string> logs;
    Gate parked;
    WaitCounter accepted;
    Gate waiting_workers;

    Metrics metrics;
    FakeClock clock(kStart);
    std::vector<std::unique_ptr<BatchSink>> sinks;
    sinks.push_back(
        std::make_unique<FakeSink>([kind](DeltaBatch&, const std::stop_token&) -> Result<void> {
          return fail(kind, "sink error");
        }));

    ManagerHooks hooks;
    hooks.log = [&](std::string_view msg) {
      const std::scoped_lock lock(log_mu);
      logs.emplace_back(msg);
    };
    hooks.on_event_accepted = [&](int) { accepted.bump(); };
    hooks.on_worker_parked = [&](int) { parked.open(); };
    hooks.on_stop_wait_workers = [&] { waiting_workers.open(); };
    hooks.post_cancel_grace = 2s;

    Manager mgr(cfg, std::move(sinks), metrics, clock, std::move(hooks));
    ASSERT_TRUE(mgr.start().has_value());

    ASSERT_TRUE(mgr.dispatch_event(make_event("obj.txt")));
    ASSERT_TRUE(accepted.wait_for(1, "counter worker to accept obj.txt"));
    clock.advance(cfg.flush_interval());
    ASSERT_TRUE(parked.wait("worker to park on sink error"));

    ShutdownResult res;
    std::jthread stopper([&] { res = mgr.stop(50ms); });
    ASSERT_TRUE(waiting_workers.wait("stop() waiting for parked worker"));
    clock.advance(50ms);
    stopper.join();

    EXPECT_EQ(res.state, ShutdownState::kIncomplete);
    ASSERT_EQ(logs.size(), 1U);
    EXPECT_EQ(logs[0],
              "worker parked: worker=0 phase=flush class=unclassified cause=sink error "
              "action=await_shutdown_restart");
    EXPECT_EQ(metrics.get_gauge(Metric::kReadyState), 0);
    EXPECT_EQ(metrics.get(Metric::kShutdownDroppedDelta), 1U);
    assert_pipeline_conservation(metrics.snapshot(), 0);
  }
}

}  // namespace
}  // namespace tiering::ingress
