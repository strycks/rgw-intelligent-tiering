// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/agent/assembly.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <latch>
#include <memory>
#include <span>
#include <sstream>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include "tiering/agent/config.h"
#include "tiering/agent/metrics.h"
#include "tiering/agent/reaper.h"
#include "tiering/clock.h"
#include "tiering/error.h"
#include "tiering/fake_clock.h"
#include "tiering/fake_pools.h"
#include "tiering/policy.h"
#include "tiering/store.h"

namespace tiering::agent {
namespace {

using namespace std::chrono_literals;

TEST(Assembly, StartupLogMatchesGoGoldenLines) {
  {
    Config cfg;
    cfg.transition_socket = "/run/transition.sock";
    cfg.policy = Policy{
        .ewma_alpha = 0.5,
        .tiers =
            {
                {"STANDARD", {}, 1.0},
                {"COLD", {}, 0.25},
                {"GLACIER", {}, 0.0},
            },
        .min_object_size_bytes = 0,
        .defer_days = 0,
        .max_eval_horizon_days = 0,
    };
    const auto line = make_startup_log(cfg, 86400, "tiering-v1-d86400", {1}).line();
    ASSERT_TRUE(line.has_value());
    EXPECT_EQ(
        *line,
        R"({"event":"startup","day_seconds":86400,"namespace":"tiering-v1-d86400","worker_count":2,"ingress_ids":[1],"transition_socket":"/run/transition.sock","transition_lane_size":1,"transition_lane_capacity":64,"policy":{"ewma_alpha":0.5,"tiers":[{"storage_class":"STANDARD","also_matches":[],"min_score":1},{"storage_class":"COLD","also_matches":[],"min_score":0.25},{"storage_class":"GLACIER","also_matches":[],"min_score":0}],"min_object_size_bytes":0,"defer_days":0,"max_eval_horizon_days":0},"dispatch_rate_per_sec":200,"transitiond_breaker_failures":5,"holdoff_max_entries":100000,"drop_log_full_per_interval":20,"agent_shard_count":1,"agent_shard_index":0,"scheduler_scan_concurrency":8,"schedule_reap_workers":4,"schedule_reap_ops_per_sec":100})"
        "\n");
  }
  {
    Config cfg;
    cfg.worker_count = 6;
    cfg.transition_socket = "/var/run/rgw/trans.sock";
    cfg.transition_lane_size = 3;
    cfg.transition_lane_capacity = 128;
    cfg.dispatch_rate_per_sec = 50;
    cfg.transitiond_breaker_failures = 7;
    cfg.holdoff_max_entries = 500;
    cfg.drop_log_full_per_interval = 3;
    cfg.agent_shard_count = 4;
    cfg.agent_shard_index = 2;
    cfg.scheduler_scan_concurrency = 12;
    cfg.schedule_reap_workers = 3;
    cfg.schedule_reap_ops_per_sec = 25;
    cfg.policy = Policy{
        .ewma_alpha = 0.25,
        .tiers =
            {
                {"STANDARD", {"STANDARD_IA", "ONEZONE_IA"}, 1.0},
                {"COLD", {"ARCHIVE"}, 0.125},
                {"DEEP", {}, 0.0},
            },
        .min_object_size_bytes = 1048576,
        .defer_days = 7,
        .max_eval_horizon_days = 3650,
    };
    const auto line = make_startup_log(cfg, 60, "ns-a&b<c>-d60", {3, 7, 4294967295U}).line();
    ASSERT_TRUE(line.has_value());
    EXPECT_EQ(
        *line,
        R"({"event":"startup","day_seconds":60,"namespace":"ns-a\u0026b\u003cc\u003e-d60","worker_count":6,"ingress_ids":[3,7,4294967295],"transition_socket":"/var/run/rgw/trans.sock","transition_lane_size":3,"transition_lane_capacity":128,"policy":{"ewma_alpha":0.25,"tiers":[{"storage_class":"STANDARD","also_matches":["STANDARD_IA","ONEZONE_IA"],"min_score":1},{"storage_class":"COLD","also_matches":["ARCHIVE"],"min_score":0.125},{"storage_class":"DEEP","also_matches":[],"min_score":0}],"min_object_size_bytes":1048576,"defer_days":7,"max_eval_horizon_days":3650},"dispatch_rate_per_sec":50,"transitiond_breaker_failures":7,"holdoff_max_entries":500,"drop_log_full_per_interval":3,"agent_shard_count":4,"agent_shard_index":2,"scheduler_scan_concurrency":12,"schedule_reap_workers":3,"schedule_reap_ops_per_sec":25})"
        "\n");
  }
  {
    Config cfg;
    cfg.transition_socket = "/run/t.sock";
    cfg.policy = Policy{
        .ewma_alpha = 0.5,
        .tiers = {{"STANDARD", {}, 0.0}},
        .min_object_size_bytes = 0,
        .defer_days = 0,
        .max_eval_horizon_days = 0,
    };
    const auto line = make_startup_log(cfg, 86400, "tiering-v1", {}).line();
    ASSERT_TRUE(line.has_value());
    EXPECT_EQ(
        *line,
        R"({"event":"startup","day_seconds":86400,"namespace":"tiering-v1","worker_count":2,"ingress_ids":[],"transition_socket":"/run/t.sock","transition_lane_size":1,"transition_lane_capacity":64,"policy":{"ewma_alpha":0.5,"tiers":[{"storage_class":"STANDARD","also_matches":[],"min_score":0}],"min_object_size_bytes":0,"defer_days":0,"max_eval_horizon_days":0},"dispatch_rate_per_sec":200,"transitiond_breaker_failures":5,"holdoff_max_entries":100000,"drop_log_full_per_interval":20,"agent_shard_count":1,"agent_shard_index":0,"scheduler_scan_concurrency":8,"schedule_reap_workers":4,"schedule_reap_ops_per_sec":100})"
        "\n");
  }
  {
    Config cfg;
    cfg.worker_count = 4;
    cfg.transition_socket = "/run/transition.sock";
    cfg.transition_lane_size = 2;
    cfg.transition_lane_capacity = 8;
    cfg.dispatch_rate_per_sec = 0;
    cfg.transitiond_breaker_failures = 0;
    cfg.holdoff_max_entries = 0;
    cfg.drop_log_full_per_interval = 0;
    cfg.agent_shard_count = 1;
    cfg.agent_shard_index = 0;
    cfg.scheduler_scan_concurrency = 1;
    cfg.schedule_reap_workers = 1;
    cfg.schedule_reap_ops_per_sec = 0;
    cfg.policy = Policy{
        .ewma_alpha = 0.1,
        .tiers =
            {
                {"HOT", {}, 1.5},
                {"WARM", {}, 1e-7},
                {"COLD", {}, 0.3333333333333333},
                {"GLACIER", {}, 0.0},
            },
        .min_object_size_bytes = 4096,
        .defer_days = 2,
        .max_eval_horizon_days = 90,
    };
    const auto line = make_startup_log(cfg, 3600, "tiering", {1, 2}).line();
    ASSERT_TRUE(line.has_value());
    EXPECT_EQ(
        *line,
        R"({"event":"startup","day_seconds":3600,"namespace":"tiering","worker_count":4,"ingress_ids":[1,2],"transition_socket":"/run/transition.sock","transition_lane_size":2,"transition_lane_capacity":8,"policy":{"ewma_alpha":0.1,"tiers":[{"storage_class":"HOT","also_matches":[],"min_score":1.5},{"storage_class":"WARM","also_matches":[],"min_score":1e-7},{"storage_class":"COLD","also_matches":[],"min_score":0.3333333333333333},{"storage_class":"GLACIER","also_matches":[],"min_score":0}],"min_object_size_bytes":4096,"defer_days":2,"max_eval_horizon_days":90},"dispatch_rate_per_sec":0,"transitiond_breaker_failures":0,"holdoff_max_entries":0,"drop_log_full_per_interval":0,"agent_shard_count":1,"agent_shard_index":0,"scheduler_scan_concurrency":1,"schedule_reap_workers":1,"schedule_reap_ops_per_sec":0})"
        "\n");
  }
}

TEST(Assembly, DispatchGuardZeroSwitchesOffParts) {
  FakeClock clock{WallTime(1000s)};
  Metrics metrics;
  const Config defaults;

  const auto all = build_dispatch_guard(defaults, clock, metrics);
  EXPECT_NE(all.limiter, nullptr);
  EXPECT_NE(all.breaker, nullptr);
  EXPECT_NE(all.holdoff, nullptr);
  EXPECT_NE(all.drop_log, nullptr);

  Config no_limiter = defaults;
  no_limiter.dispatch_rate_per_sec = 0;
  const auto g2 = build_dispatch_guard(no_limiter, clock, metrics);
  EXPECT_EQ(g2.limiter, nullptr);
  EXPECT_NE(g2.breaker, nullptr);
  EXPECT_NE(g2.holdoff, nullptr);
  EXPECT_NE(g2.drop_log, nullptr);

  Config no_breaker = defaults;
  no_breaker.transitiond_breaker_failures = 0;
  const auto g3 = build_dispatch_guard(no_breaker, clock, metrics);
  EXPECT_NE(g3.limiter, nullptr);
  EXPECT_EQ(g3.breaker, nullptr);
  EXPECT_NE(g3.holdoff, nullptr);
  EXPECT_NE(g3.drop_log, nullptr);

  Config no_holdoff = defaults;
  no_holdoff.holdoff_max_entries = 0;
  const auto g4 = build_dispatch_guard(no_holdoff, clock, metrics);
  EXPECT_NE(g4.limiter, nullptr);
  EXPECT_NE(g4.breaker, nullptr);
  EXPECT_EQ(g4.holdoff, nullptr);
  EXPECT_NE(g4.drop_log, nullptr);
}

TEST(Assembly, BuildScanAndReaperWiresStoresAndLimiter) {
  FakePools pools;
  FakeClock clock{WallTime(1000s)};
  std::ostringstream out;
  Logger logger(out);

  Config cfg;
  cfg.scheduler_scan_concurrency = 3;
  cfg.schedule_reap_workers = 2;
  cfg.schedule_reap_ops_per_sec = 0;
  cfg.schedule_reap_queue_capacity = 10;

  std::vector<FakeStore<ScheduleStore>*> made;
  auto factory = [&]() -> Result<std::unique_ptr<ScheduleStore>> {
    auto store = pools.schedule();
    made.push_back(store.get());
    return store;
  };

  Metrics m1;
  auto built = build_scan_and_reaper(cfg, factory, clock, m1, &logger);
  ASSERT_TRUE(built.has_value());
  EXPECT_EQ(made.size(), 5U);
  ASSERT_EQ(built->scan_stores.size(), 3U);
  for (std::size_t i = 0; i < 3; ++i) {
    EXPECT_EQ(built->scan_stores[i].get(), made[i]);
  }
  EXPECT_EQ(built->reap_limiter, nullptr);
  ASSERT_NE(built->reaper, nullptr);

  auto seed = pools.schedule();
  std::latch done(5);
  std::vector<std::uint64_t> versions;
  versions.reserve(5);
  for (int i = 0; i < 5; ++i) {
    const std::string oid = "1..r.0." + std::to_string(i);
    const std::string key = "v";
    ASSERT_TRUE(seed->insert(oid, {&key, 1}));
    ASSERT_TRUE(seed->remove_key(oid, key));
    auto page = seed->read_page(oid, "", 10);
    ASSERT_TRUE(page.has_value());
    versions.push_back(page->version);
  }
  for (std::size_t i = 3; i < 5; ++i) {
    made[i]->faults.set_hook(FakeOp::RemoveIfVersion, [&](std::size_t, const FakeCall&) {
      done.count_down();
      return FakeAction::Proceed;
    });
  }

  built->reaper->start();
  for (int i = 0; i < 5; ++i) {
    const std::string oid = "1..r.0." + std::to_string(i);
    const auto version = versions[static_cast<std::size_t>(i)];
    EXPECT_EQ(built->reaper->enqueue(oid, version), ReapStatus::kAccepted);
  }
  done.wait();
  built->reaper->stop();

  EXPECT_EQ(m1.schedule_oid_removed.load(), 5U);
  EXPECT_EQ(built->reaper->pending_len(), 0U);
  EXPECT_TRUE(pools.names(FakePool::Schedule).empty());
  for (std::size_t i = 0; i < 3; ++i) {
    EXPECT_EQ(made[i]->faults.calls(FakeOp::RemoveIfVersion), 0U);
  }
  EXPECT_EQ(made[3]->faults.calls(FakeOp::RemoveIfVersion) +
                made[4]->faults.calls(FakeOp::RemoveIfVersion),
            5U);

  // Positive ops_per_sec enables the reaper limiter.
  cfg.schedule_reap_ops_per_sec = 7;
  Metrics m2;
  auto with_limiter = build_scan_and_reaper(cfg, factory, clock, m2, &logger);
  ASSERT_TRUE(with_limiter.has_value());
  EXPECT_NE(with_limiter->reap_limiter, nullptr);
  EXPECT_NE(with_limiter->reaper, nullptr);

  // Zero reap workers switches the reaper off.
  cfg.schedule_reap_workers = 0;
  Metrics m3;
  auto no_reaper = build_scan_and_reaper(cfg, factory, clock, m3, &logger);
  ASSERT_TRUE(no_reaper.has_value());
  EXPECT_EQ(no_reaper->reap_limiter, nullptr);
  EXPECT_EQ(no_reaper->reaper, nullptr);
  EXPECT_EQ(no_reaper->scan_stores.size(), 3U);
}

TEST(Assembly, BuildScanAndReaperFailsCleanlyAtEveryPosition) {
  struct TrackedStore final : ScheduleStore {
    explicit TrackedStore(int& open) : open_count(open) { ++open_count; }

    TrackedStore(const TrackedStore&) = delete;
    TrackedStore& operator=(const TrackedStore&) = delete;
    TrackedStore(TrackedStore&&) = delete;
    TrackedStore& operator=(TrackedStore&&) = delete;

    ~TrackedStore() override { --open_count; }

    Result<void> list_objects(const ObjectVisitor&, std::stop_token) override { return {}; }

    Result<VersionedKeyPage> read_page(std::string_view, std::string_view, std::size_t) override {
      return VersionedKeyPage{};
    }

    Result<bool> has_key(std::string_view, std::string_view) override { return false; }

    Result<void> insert(std::string_view, std::span<const std::string>) override { return {}; }

    Result<void> remove_key(std::string_view, std::string_view) override { return {}; }

    Result<void> remove_object(std::string_view) override { return {}; }

    Result<void> remove_object_if_version(std::string_view, std::uint64_t) override { return {}; }

    int& open_count;
  };

  FakeClock clock{WallTime(1000s)};
  Metrics metrics;
  Config cfg;
  cfg.scheduler_scan_concurrency = 3;
  cfg.schedule_reap_workers = 2;
  cfg.schedule_reap_queue_capacity = 10;

  for (int fail_at = 1; fail_at <= 5; ++fail_at) {
    int open_count = 0;
    int calls = 0;
    auto res = build_scan_and_reaper(
        cfg,
        [&]() -> Result<std::unique_ptr<ScheduleStore>> {
          if (++calls == fail_at) {
            return fail(ErrorKind::kTransient, "open failed");
          }
          return std::make_unique<TrackedStore>(open_count);
        },
        clock, metrics);
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(calls, fail_at);
    EXPECT_EQ(open_count, 0) << "leaked store when failing at position " << fail_at;
  }

  // Null store returned by factory is rejected cleanly.
  int open_count = 0;
  int calls = 0;
  auto res = build_scan_and_reaper(
      cfg,
      [&]() -> Result<std::unique_ptr<ScheduleStore>> {
        if (++calls == 2) {
          return std::unique_ptr<ScheduleStore>{};
        }
        return std::make_unique<TrackedStore>(open_count);
      },
      clock, metrics);
  ASSERT_FALSE(res.has_value());
  EXPECT_EQ(res.error().kind, ErrorKind::kPermanent);
  EXPECT_EQ(open_count, 0);
}

TEST(Assembly, MakeJitterIsDeterministicAndBounded) {
  auto a = make_jitter(42);
  auto b = make_jitter(42);
  for (int i = 0; i < 32; ++i) {
    const double va = a();
    const double vb = b();
    EXPECT_DOUBLE_EQ(va, vb);
    EXPECT_GE(va, 0.0);
    EXPECT_LT(va, 1.0);
  }
}

}  // namespace
}  // namespace tiering::agent
