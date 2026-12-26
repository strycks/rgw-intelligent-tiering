// SPDX-License-Identifier: LGPL-2.1-or-later
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <random>
#include <set>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include "scheduler_env.h"
#include "tiering/agent/config.h"
#include "tiering/agent/job.h"
#include "tiering/agent/metrics.h"
#include "tiering/agent/reaper.h"
#include "tiering/agent/scheduler.h"
#include "tiering/bounded_queue.h"
#include "tiering/error.h"
#include "tiering/fake_clock.h"
#include "tiering/fake_pools.h"
#include "tiering/store.h"

namespace tiering::agent {
namespace {

TEST(SchedulerScale, RandomizedMultiReaderRunPreservesOrderKeysAndReservations) {
  for (std::uint32_t seed : {17U, 42U, 99U}) {
    std::mt19937 rng(seed);
    FakePools pools;
    auto sched_store = pools.schedule();
    auto inserter_store = pools.schedule();
    auto reap_store = pools.schedule();

    constexpr int kDays = 3;
    constexpr int kOidsPerDay = 6;
    std::vector<std::string> all_oids;
    all_oids.reserve(static_cast<std::size_t>(kDays) * static_cast<std::size_t>(kOidsPerDay));
    // Build the expected initial-key sequence directly from the test's own input.
    std::vector<std::tuple<std::int64_t, std::string, std::string>> expected_all_init;
    for (int d = 1; d <= kDays; ++d) {
      for (int i = 0; i < kOidsPerDay; ++i) {
        const std::string oid = std::to_string(d) + "..b" + two_digits(i) + ".0.0";
        all_oids.push_back(oid);
        if ((d == 1 && i == 0) || (i % 3 == 0 && d > 1)) {
          make_empty_oid(*sched_store, oid);
        } else {
          const std::string key = "init-" + std::to_string(d) + "-" + two_digits(i);
          insert_key(*sched_store, oid, key);
          expected_all_init.emplace_back(d, oid, key);
        }
      }
    }

    constexpr int kReaders = 4;
    std::vector<std::unique_ptr<ScheduleStore>> scan_stores;
    std::vector<FakeStore<ScheduleStore>*> raw_scan_stores;
    scan_stores.reserve(kReaders);
    raw_scan_stores.reserve(kReaders);
    std::atomic<int> read_count = 0;
    const int stop_after = std::uniform_int_distribution<int>(10, 16)(rng);
    std::stop_source stop_source;
    std::mutex rng_mutex;

    Gate before_remove;
    Gate inserted_during_remove;
    Gate conflict_done;
    std::atomic<bool> hooked_once = false;
    reap_store->faults.set_hook(FakeOp::RemoveIfVersion,
                                [&](std::size_t, const FakeCall& call) -> Result<FakeAction> {
                                  if (call.oid == "1..b00.0.0" && !hooked_once.exchange(true)) {
                                    before_remove.open();
                                    inserted_during_remove.wait();
                                  }
                                  return FakeAction::Proceed;
                                });

    for (int w = 0; w < kReaders; ++w) {
      auto fs = pools.schedule();
      raw_scan_stores.push_back(fs.get());
      auto page_hook = [&](std::size_t, const FakeCall& call) -> Result<FakeAction> {
        const int n = read_count.fetch_add(1) + 1;
        int action = 0;
        int yields = 0;
        {
          const std::scoped_lock lock(rng_mutex);
          action = std::uniform_int_distribution<int>(0, 9)(rng);
          yields = std::uniform_int_distribution<int>(0, 3)(rng);
        }
        for (int y = 0; y < yields; ++y) {
          std::this_thread::yield();
        }
        if (n == stop_after) {
          stop_source.request_stop();
        }
        if (call.oid != "1..b00.0.0" && call.oid != "1..b01.0.0" && action == 0) {
          return fail(ErrorKind::kTransient, "random read error");
        }
        return FakeAction::Proceed;
      };
      fs->faults.set_hook(FakeOp::Page, page_hook);
      scan_stores.push_back(std::move(fs));
    }

    // Force an insertion between the empty read and conditional removal of 1..b00.0.0.
    std::set<std::pair<std::string, std::string>> inserted_keys;
    std::mutex inserted_mutex;
    std::jthread inserter([&] {
      before_remove.wait();
      const std::string race_key = "race-ins";
      ASSERT_TRUE(inserter_store->insert("1..b00.0.0", {&race_key, 1}));
      {
        const std::scoped_lock lock(inserted_mutex);
        inserted_keys.emplace("1..b00.0.0", race_key);
      }
      inserted_during_remove.open();

      std::mt19937 ins_rng(seed + 1000U);
      for (int i = 0; i < 40; ++i) {
        const auto& oid =
            all_oids[std::uniform_int_distribution<std::size_t>(0, all_oids.size() - 1)(ins_rng)];
        const std::string key = "ins-" + std::to_string(i);
        ASSERT_TRUE(inserter_store->insert(oid, {&key, 1}));
        const std::scoped_lock lock(inserted_mutex);
        inserted_keys.emplace(oid, key);
      }
    });

    Config cfg;
    cfg.close_grace_ms = 0;
    cfg.scheduler_scan_concurrency = kReaders;
    cfg.schedule_page_size = 2;
    FakeClock clock(unix_time(5 * 86400 + 100));
    Metrics metrics;
    JobQueue queue(128);
    InflightSet inflight;
    std::vector<std::unique_ptr<ScheduleStore>> reap_stores;
    reap_stores.push_back(std::move(reap_store));
    Reaper reaper({.stores = std::move(reap_stores),
                   .capacity = 64,
                   .metrics = &metrics,
                   .on_item_done = [&](std::string_view oid) {
                     if (oid == "1..b00.0.0") {
                       conflict_done.open();
                     }
                   }});
    reaper.start();

    Scheduler scheduler({.config = cfg,
                         .day_seconds = 86400,
                         .clock = clock,
                         .store = std::move(sched_store),
                         .scan_stores = std::move(scan_stores),
                         .queue = queue,
                         .inflight = inflight,
                         .metrics = &metrics,
                         .reaper = &reaper});

    const auto tick_res = scheduler.tick(3, stop_source.get_token());
    // Unblock inserter in case stop happened before 1..b00.0.0 reached RemoveIfVersion.
    if (hooked_once.load()) {
      conflict_done.wait();
    } else {
      while (reaper.pending("1..b00.0.0")) {
        if (hooked_once.load()) {
          conflict_done.wait();
          break;
        }
        std::this_thread::yield();
      }
      before_remove.open();
    }
    inserter.join();
    reaper.stop();

    ASSERT_FALSE(tick_res);
    EXPECT_EQ(tick_res.error().kind, ErrorKind::kCancelled);
    EXPECT_GE(metrics.schedule_reap_version_mismatch.load(), 1U);

    // Drain tick 1 while keeping reservations alive so tick 2 emits only remaining keys.
    std::vector<InflightSet::Reservation> held;
    std::vector<Job> tick1_jobs;
    auto check_strict_order = [](const std::vector<Job>& jobs) {
      for (std::size_t i = 1; i < jobs.size(); ++i) {
        const auto oid_prev =
            std::to_string(jobs[i - 1].day) + ".." + jobs[i - 1].bucket.instance + ".0.0";
        const auto oid_cur = std::to_string(jobs[i].day) + ".." + jobs[i].bucket.instance + ".0.0";
        EXPECT_LT(std::tie(jobs[i - 1].day, oid_prev, jobs[i - 1].key),
                  std::tie(jobs[i].day, oid_cur, jobs[i].key));
      }
    };
    while (queue.size() > 0) {
      auto popped = queue.pop();
      ASSERT_TRUE(popped.item.has_value());
      if (popped.item) {
        tick1_jobs.push_back(popped.item->job());
        held.push_back(std::move(*popped.item));
      }
    }
    ASSERT_FALSE(tick1_jobs.empty());
    check_strict_order(tick1_jobs);

    // Resume without errors or cancellation and verify every input init key appears once.
    for (auto* fs : raw_scan_stores) {
      fs->faults.set_hook(FakeOp::Page, {});
    }
    ASSERT_TRUE(scheduler.tick(3));
    std::vector<Job> tick2_jobs;
    while (queue.size() > 0) {
      auto popped = queue.pop();
      ASSERT_TRUE(popped.item.has_value());
      if (popped.item) {
        tick2_jobs.push_back(popped.item->job());
        held.push_back(std::move(*popped.item));
      }
    }
    check_strict_order(tick2_jobs);

    std::vector<std::tuple<std::int64_t, std::string, std::string>> actual_init;
    for (const auto& res : held) {
      const auto& job = res.job();
      if (job.key.starts_with("init-")) {
        const std::string oid = std::to_string(job.day) + ".." + job.bucket.instance + ".0.0";
        actual_init.emplace_back(job.day, oid, job.key);
      }
    }
    std::sort(actual_init.begin(), actual_init.end());
    EXPECT_EQ(actual_init, expected_all_init);

    // Releasing all held reservations must return inflight to zero.
    held.clear();
    EXPECT_EQ(inflight.size(), 0U);

    // No concurrently inserted key may have been lost by conditional removal.
    for (const auto& [oid, key] : inserted_keys) {
      const auto val = pools.get(FakePool::Schedule, oid, key);
      EXPECT_TRUE(val.has_value()) << "lost inserted key " << key << " in " << oid;
    }
  }
}

}  // namespace
}  // namespace tiering::agent
