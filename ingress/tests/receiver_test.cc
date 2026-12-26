// SPDX-License-Identifier: LGPL-2.1-or-later
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <memory>
#include <mutex>
#include <set>
#include <stop_token>
#include <string>
#include <utility>
#include <vector>

#include "pipeline_test_support.h"
#include "tiering/access_event.h"
#include "tiering/error.h"
#include "tiering/fake_clock.h"
#include "tiering/ingress/config.h"
#include "tiering/ingress/metrics.h"
#include "tiering/ingress/pipeline.h"

namespace tiering::ingress {
namespace {

using namespace std::chrono_literals;
using test::assert_socket_conservation;
using test::FakeSink;
using test::Gate;
using test::kStart;
using test::make_config;
using test::make_event;
using test::send_raw_packet;
using test::ShortTempDir;
using test::total_flushed;
using test::WaitCounter;

TEST(Pipeline, RoutesDistinctIdentitiesAcrossWorkersAndKeepsEachConsistent) {
  ShortTempDir tmp("rte");
  Config cfg = make_config(tmp, 4);

  std::mutex seen_mu;
  std::vector<std::set<std::string>> worker_keys(4);
  std::vector<FakeSink*> raw_sinks;
  std::vector<std::unique_ptr<BatchSink>> sinks;
  for (int w = 0; w < 4; ++w) {
    auto s = std::make_unique<FakeSink>(
        [&, w](DeltaBatch& batch, const std::stop_token&) -> Result<void> {
          const std::scoped_lock lock(seen_mu);
          for (const auto& [id, entry] : batch) {
            (void)entry;
            worker_keys[static_cast<std::size_t>(w)].insert(id.storage_key);
          }
          batch.clear();
          return {};
        });
    raw_sinks.push_back(s.get());
    sinks.push_back(std::move(s));
  }

  Metrics metrics;
  FakeClock clock(kStart);
  Manager mgr(cfg, std::move(sinks), metrics, clock);
  ASSERT_TRUE(mgr.start().has_value());

  // Send 20 distinct keys twice each.
  for (int round = 0; round < 2; ++round) {
    for (int i = 0; i < 20; ++i) {
      ASSERT_TRUE(mgr.dispatch_event(make_event("obj-" + std::to_string(i))));
    }
  }

  ASSERT_EQ(mgr.stop(2s).state, ShutdownState::kClean);

  std::size_t active_workers = 0;
  std::set<std::string> all_keys;
  for (const auto& keys : worker_keys) {
    if (!keys.empty()) {
      ++active_workers;
    }
    for (const auto& k : keys) {
      // Every identity must appear on exactly one worker.
      EXPECT_TRUE(all_keys.insert(k).second) << "duplicate routing for key " << k;
    }
  }
  EXPECT_GE(active_workers, 2U);
  EXPECT_EQ(all_keys.size(), 20U);
  (void)raw_sinks;
}

TEST(Pipeline, OverlongDatagramIsCountedAsInvalid) {
  ShortTempDir tmp("ovl");
  Config cfg = make_config(tmp, 1);
  cfg.max_identity_bytes = 64;

  WaitCounter packets;
  Metrics metrics;
  FakeClock clock(kStart);
  std::vector<std::unique_ptr<BatchSink>> sinks;
  auto sink = std::make_unique<FakeSink>();
  const FakeSink* raw_sink = sink.get();
  sinks.push_back(std::move(sink));

  ManagerHooks hooks;
  hooks.on_packet_processed = [&] { packets.bump(); };
  Manager mgr(cfg, std::move(sinks), metrics, clock, std::move(hooks));
  ASSERT_TRUE(mgr.start().has_value());

  // Valid packet larger than configured max_identity_bytes (64).
  const auto over_limit = encode_access_event(make_event(std::string(100, 'x')), 4096);
  ASSERT_TRUE(over_limit.has_value());
  send_raw_packet(cfg.socket_path, *over_limit);

  // Packet larger than max wire packet size.
  const std::vector<std::byte> huge(kAccessEventMaxPacketSize + 512, std::byte{0x41});
  send_raw_packet(cfg.socket_path, huge);

  // One valid packet to confirm receiver keeps working cleanly.
  const auto ok_pkt = encode_access_event(make_event("ok.txt"), 64);
  ASSERT_TRUE(ok_pkt.has_value());
  send_raw_packet(cfg.socket_path, *ok_pkt);

  ASSERT_TRUE(packets.wait_for(3, "receiver to process 3 datagrams"));
  const ShutdownResult res = mgr.stop(2s);
  EXPECT_EQ(res.state, ShutdownState::kClean);

  const MetricsSnapshot snap = metrics.snapshot();
  EXPECT_EQ(snap.get(Metric::kReceivedPackets), 3U);
  EXPECT_EQ(snap.get(Metric::kInvalidTruncatedPackets), 2U);
  EXPECT_EQ(snap.get(Metric::kValidEvents), 1U);
  assert_socket_conservation(snap, raw_sink->flushed_delta());
}

TEST(Pipeline, ReceiverNeverBlocksAndDropsExactlyOnceWhenEventQueueIsFull) {
  ShortTempDir tmp("qfl");
  Config cfg = make_config(tmp, 1);
  cfg.event_queue_capacity = 2;

  Gate counter_blocked;
  Gate release_counter;
  WaitCounter packets;

  Metrics metrics;
  FakeClock clock(kStart);
  std::vector<FakeSink*> raw_sinks;
  std::vector<std::unique_ptr<BatchSink>> sinks;
  auto sink = std::make_unique<FakeSink>();
  raw_sinks.push_back(sink.get());
  sinks.push_back(std::move(sink));

  std::atomic<bool> block_first = true;
  ManagerHooks hooks;
  hooks.on_event_accepted = [&](int) {
    if (block_first.exchange(false)) {
      counter_blocked.open();
      release_counter.wait("release_counter");
    }
  };
  hooks.on_packet_processed = [&] { packets.bump(); };

  Manager mgr(cfg, std::move(sinks), metrics, clock, std::move(hooks));
  ASSERT_TRUE(mgr.start().has_value());

  // Event 1 is accepted and holds the counter worker inside on_event_accepted.
  const auto p1 = encode_access_event(make_event("k1"));
  ASSERT_TRUE(p1.has_value());
  send_raw_packet(cfg.socket_path, *p1);
  ASSERT_TRUE(counter_blocked.wait("counter worker blocked on k1"));

  // Events 2 and 3 fill the capacity-2 event queue; event 4 must hit worker_queue_drop.
  for (const char* name : {"k2", "k3", "k4"}) {
    const auto pkt = encode_access_event(make_event(name));
    ASSERT_TRUE(pkt.has_value());
    send_raw_packet(cfg.socket_path, *pkt);
  }
  ASSERT_TRUE(packets.wait_for(4, "receiver to process all 4 datagrams"));

  EXPECT_EQ(metrics.get(Metric::kWorkerQueueDrop), 1U);
  EXPECT_EQ(metrics.get(Metric::kActiveLimitDrop), 0U);

  release_counter.open();
  const ShutdownResult res = mgr.stop(2s);
  EXPECT_EQ(res.state, ShutdownState::kClean);
  EXPECT_EQ(total_flushed(raw_sinks), 3U);
  assert_socket_conservation(metrics.snapshot(), total_flushed(raw_sinks));
}

}  // namespace
}  // namespace tiering::ingress
