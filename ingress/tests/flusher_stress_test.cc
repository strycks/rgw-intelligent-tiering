// SPDX-License-Identifier: LGPL-2.1-or-later
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <random>
#include <stop_token>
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
#include "tiering/store.h"

namespace tiering::ingress {
namespace {

using namespace std::chrono_literals;
using test::Gate;
using test::kStart;
using test::make_config;
using test::ShortTempDir;
using test::WaitCounter;

TEST(Flusher, RandomizedFaultsPreserveDeltaConservationAndCounterTotals) {
  for (std::uint64_t seed = 1; seed <= 12; ++seed) {
    for (const bool inject_stop : {false, true}) {
      SCOPED_TRACE("seed=" + std::to_string(seed) + " stop=" + std::to_string(inject_stop));
      TestHarness h(99);
      h.cfg.batch_max_keys = 3;
      h.cfg.control_max_attempts = 4;
      h.cfg.counter_read_max_attempts = 4;
      h.cfg.counter_set_max_attempts = 4;
      h.cfg.counter_cas_conflict_max_attempts = 3;
      h.cfg.schedule_max_attempts = 3;
      ShortTempDir tmp("fault");
      h.cfg.socket_path = (tmp.path() / "access.sock").string();
      h.cfg.lock_path = (tmp.path() / "lock").string();
      h.cfg.worker_shard_cnt = 1;
      h.cfg.flush_interval_ms = 60000;
      // Include a mixed overflow and conflict round alongside the random failures.
      const bool mixed = seed == 1 && !inject_stop;
      using Totals = std::map<std::pair<std::string, std::string>, std::int64_t>;
      Totals expected;
      Totals deltas;
      std::uint64_t applied = 0;
      bool last_swap_applied = false;
      const auto full_oid = counter_oid("", "b-0", 0, h.cfg.ingress_id, 0);
      if (mixed) {
        const auto max = std::numeric_limits<std::int64_t>::max();
        h.pools.set(FakePool::Counter, full_oid, "k-0", std::to_string(max));
        expected[{full_oid, "k-0"}] = max;
      }

      std::mt19937_64 prng(seed * 1009ULL + (inject_stop ? 1ULL : 0ULL));
      std::uniform_int_distribution<int> pct(0, 99);
      std::stop_source stop;
      std::atomic<std::size_t> op_count = 0;
      const std::size_t stop_at = inject_stop ? (1U + (prng() % 20U)) : 0U;

      auto maybe_stop = [&] {
        const std::size_t cur = ++op_count;
        if (inject_stop && cur == stop_at) {
          stop.request_stop();
        }
      };

      h.control->faults.set_hook(FakeOp::Read,
                                 [&](std::size_t, const FakeCall&) -> Result<FakeAction> {
                                   maybe_stop();
                                   if (mixed) {
                                     return FakeAction::Proceed;
                                   }
                                   const int roll = pct(prng);
                                   if (roll < 20) {
                                     return fail(ErrorKind::kTransient, "ctrl read transient");
                                   }
                                   if (roll < 25) {
                                     return FakeAction::LoseReply;
                                   }
                                   return FakeAction::Proceed;
                                 });
      h.control->faults.set_hook(FakeOp::Create,
                                 [&](std::size_t, const FakeCall&) -> Result<FakeAction> {
                                   maybe_stop();
                                   const int roll = pct(prng);
                                   if (roll < 20) {
                                     return fail(ErrorKind::kTransient, "ctrl create transient");
                                   }
                                   if (roll < 30) {
                                     return FakeAction::LoseReply;
                                   }
                                   return FakeAction::Proceed;
                                 });
      h.control->faults.set_hook(
          FakeOp::Rename, [&](std::size_t, const FakeCall&) -> Result<FakeAction> {
            maybe_stop();
            const int roll = pct(prng);
            if (!mixed && roll < 20) {
              return fail(ErrorKind::kTransient, "rename transient");
            }
            return roll < 30 && !mixed ? FakeAction::LoseReply : FakeAction::Proceed;
          });
      h.counter->faults.set_hook(FakeOp::Read,
                                 [&](std::size_t n, const FakeCall&) -> Result<FakeAction> {
                                   maybe_stop();
                                   if (mixed && n >= 2 && n <= 5) {
                                     return fail(ErrorKind::kTransient, "conflict reread");
                                   }
                                   if (mixed) {
                                     return FakeAction::Proceed;
                                   }
                                   const int roll = pct(prng);
                                   if (roll < 20) {
                                     return fail(ErrorKind::kTransient, "cnt read transient");
                                   }
                                   if (roll < 25) {
                                     return FakeAction::LoseReply;
                                   }
                                   return FakeAction::Proceed;
                                 });
      h.counter->faults.set_hook(
          FakeOp::Swap, [&](std::size_t n, const FakeCall& call) -> Result<FakeAction> {
            maybe_stop();
            last_swap_applied = false;
            if (mixed && n == 1) {
              return fail(ErrorKind::kConflict, "conflict");
            }
            const int roll = pct(prng);
            if (roll < 20) {
              return fail(ErrorKind::kTransient, "cnt swap transient");
            }
            if (roll >= 40 && roll < 50) {
              return fail(ErrorKind::kUnknownOutcome, "cnt swap unknown before apply");
            }
            for (const auto& update : call.updates) {
              const auto id = std::make_pair(std::string(call.oid), std::string(update.key));
              EXPECT_FALSE(expected.contains(id));
              expected[id] = deltas.at(id);
              applied += static_cast<std::uint64_t>(expected[id]);
              last_swap_applied = true;
            }
            return roll < 40 ? FakeAction::LoseReply : FakeAction::Proceed;
          });
      h.schedule->faults.set_hook(FakeOp::Insert,
                                  [&](std::size_t, const FakeCall&) -> Result<FakeAction> {
                                    maybe_stop();
                                    const int roll = pct(prng);
                                    if (roll < 25) {
                                      return fail(ErrorKind::kTransient, "sched transient");
                                    }
                                    if (roll < 40) {
                                      return FakeAction::LoseReply;
                                    }
                                    return FakeAction::Proceed;
                                  });

      std::vector<std::unique_ptr<BatchSink>> sinks;
      sinks.push_back(std::make_unique<Flusher>(0, h.cfg, *h.control, *h.counter, *h.schedule,
                                                h.cache, h.metrics, h.clock, seed));
      ManagerHooks hooks;
      hooks.on_worker_parked = [&](int) { stop.request_stop(); };
      Manager mgr(h.cfg, std::move(sinks), h.metrics, h.clock, std::move(hooks));
      ASSERT_TRUE(mgr.start(stop.get_token()).has_value());
      std::uint64_t accepted = 0;
      for (int b = 0; b < 4; ++b) {
        const BucketId bucket{.tenant = "", .instance = "b-" + std::to_string(b)};
        const auto name = "bucket-" + std::to_string(b);
        if (b != 3) {
          seed_active(h.pools, bucket, b == 1 ? "stale" : name, 1);
        }
        for (int k = 0; k < 4; ++k) {
          const auto key = "k-" + std::to_string(k);
          const auto shard = b == 3 ? object_shard_id(djb32(key), kBootstrapNumShards) : 0;
          const auto oid = counter_oid("", bucket.instance, 0, h.cfg.ingress_id, shard);
          const auto delta = 1 + static_cast<std::int64_t>(prng() % 5);
          deltas[{oid, key}] = delta;
          for (std::int64_t i = 0; i < delta; ++i) {
            ASSERT_TRUE(mgr.dispatch_event(test::make_event(key, bucket.instance, name)));
            ++accepted;
          }
        }
      }
      ASSERT_TRUE(mgr.stop(10s).workers_joined);
      const MetricsSnapshot snap = h.metrics.snapshot();
      const std::uint64_t drops =
          snap.get(Metric::kDroppedDeltaControl) + snap.get(Metric::kDroppedDeltasBlockedBucket) +
          snap.get(Metric::kDroppedDeltasDeletedBucket) + snap.get(Metric::kDroppedDeltaRead) +
          snap.get(Metric::kDroppedDeltaSet) + snap.get(Metric::kDroppedDeltaConflict) +
          snap.get(Metric::kInvalidCounterDeltaDropped);
      const std::uint64_t committed = snap.get(Metric::kCommittedCounterDelta);
      const std::uint64_t unresolved = snap.get(Metric::kUnresolvedDelta);

      EXPECT_EQ(accepted, snap.get(Metric::kValidEvents));
      EXPECT_EQ(accepted, committed + drops + unresolved + snap.get(Metric::kShutdownDroppedDelta));
      EXPECT_EQ(snap.get_gauge(Metric::kPendingPreparedChunks), 0);
      Totals persisted;
      for (const auto& oid : h.pools.names(FakePool::Counter)) {
        std::string after;
        for (;;) {
          const auto page = h.counter->read_page(oid, after, 64);
          ASSERT_TRUE(page.has_value());
          for (const auto& kv : page->entries) {
            const auto parsed = parse_canonical_int64(kv.value);
            ASSERT_TRUE(parsed.has_value());
            persisted[{oid, kv.key}] = *parsed;
            after = kv.key;
          }
          if (!page->more) {
            break;
          }
        }
      }
      EXPECT_EQ(persisted, expected);
      // An unresolved swap parks the worker, so it is always the final swap.
      EXPECT_EQ(applied, committed + (last_swap_applied ? unresolved : 0U));
    }
  }
}

TEST(Flusher, ConcurrentFlushersShareOneControlCacheCleanly) {
  FakePools pools;
  FakeClock clock(kStart);
  Metrics metrics;
  ControlCache cache(clock, metrics);

  Config cfg;
  cfg.ingress_id = 5;
  cfg.day_seconds = kDefaultDaySeconds;
  cfg.retry_base_ms = 1;
  cfg.retry_max_ms = 5;

  constexpr int kBuckets = 8;
  constexpr int kKeysPerBucket = 10;

  std::vector<std::jthread> threads;
  threads.reserve(4);
  for (int worker = 0; worker < 4; ++worker) {
    threads.emplace_back([&, worker] {
      auto ctrl = pools.control();
      auto cnt = pools.counter();
      auto sch = pools.schedule();
      Flusher fl(worker, cfg, *ctrl, *cnt, *sch, cache, metrics, clock,
                 static_cast<std::uint64_t>(worker + 1));

      for (int round = 0; round < 3; ++round) {
        DeltaBatch batch;
        for (int b = 0; b < kBuckets; ++b) {
          const BucketId bucket{.tenant = "t", .instance = "b-" + std::to_string(b)};
          for (int k = 0; k < kKeysPerBucket; ++k) {
            const std::string key =
                make_key("w" + std::to_string(worker) + "-k" + std::to_string(k));
            batch.emplace(ObjectId{.bucket = bucket, .storage_key = key},
                          DeltaEntry{.bucket_name = "bucket-" + std::to_string(b), .count = 2});
          }
        }
        ASSERT_TRUE(fl.flush_batch(batch, {}).has_value());
        EXPECT_TRUE(batch.empty());
      }
    });
  }
  threads.clear();

  const std::uint64_t expected_total = std::uint64_t{4} * 3U * kBuckets * kKeysPerBucket * 2U;
  EXPECT_EQ(metrics.get(Metric::kCommittedCounterDelta), expected_total);
  EXPECT_EQ(cache.size(), static_cast<std::size_t>(kBuckets));
  EXPECT_EQ(metrics.get(Metric::kControlCreateAttempts), static_cast<std::uint64_t>(kBuckets));
}

}  // namespace
}  // namespace tiering::ingress
