// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/agent/assembly.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include "tiering/agent/config.h"
#include "tiering/agent/dispatch.h"
#include "tiering/agent/metrics.h"
#include "tiering/agent/reaper.h"
#include "tiering/agent/thread_group.h"
#include "tiering/clock.h"
#include "tiering/error.h"
#include "tiering/go_json.h"
#include "tiering/policy.h"
#include "tiering/store.h"

namespace tiering::agent {
namespace {

GoJson policy_to_json(const Policy& policy) {
  GoJson::Array tiers;
  tiers.reserve(policy.tiers.size());
  for (const auto& tier : policy.tiers) {
    GoJson::Array also_matches;
    also_matches.reserve(tier.also_matches.size());
    for (const auto& alias : tier.also_matches) {
      also_matches.emplace_back(alias);
    }
    tiers.emplace_back(GoJson::object({
        {"storage_class", tier.storage_class},
        {"also_matches", GoJson::array(std::move(also_matches))},
        {"min_score", tier.min_score},
    }));
  }
  return GoJson::object({
      {"ewma_alpha", policy.ewma_alpha},
      {"tiers", GoJson::array(std::move(tiers))},
      {"min_object_size_bytes", policy.min_object_size_bytes},
      {"defer_days", policy.defer_days},
      {"max_eval_horizon_days", policy.max_eval_horizon_days},
  });
}

Result<std::unique_ptr<ScheduleStore>> open_schedule_store(const ScheduleStoreFactory& make_store) {
  if (!make_store) {
    return fail(ErrorKind::kInvalid, "schedule store factory is null");
  }
  auto store = make_store();
  if (!store) {
    return std::unexpected(store.error());
  }
  if (*store == nullptr) {
    return fail(ErrorKind::kPermanent, "schedule store factory returned null");
  }
  return std::move(*store);
}

}  // namespace

Result<std::string> StartupLog::line() const {
  GoJson::Array ids;
  ids.reserve(ingress_ids.size());
  for (const auto id : ingress_ids) {
    ids.emplace_back(static_cast<std::uint64_t>(id));
  }
  auto json = go_json_dump(GoJson::object({
      {"event", "startup"},
      {"day_seconds", day_seconds},
      {"namespace", ns},
      {"worker_count", worker_count},
      {"ingress_ids", GoJson::array(std::move(ids))},
      {"transition_socket", transition_socket},
      {"transition_lane_size", transition_lane_size},
      {"transition_lane_capacity", transition_lane_capacity},
      {"policy", policy_to_json(policy)},
      {"dispatch_rate_per_sec", dispatch_rate_per_sec},
      {"transitiond_breaker_failures", transitiond_breaker_failures},
      {"holdoff_max_entries", holdoff_max_entries},
      {"drop_log_full_per_interval", drop_log_full_per_interval},
      {"agent_shard_count", agent_shard_count},
      {"agent_shard_index", agent_shard_index},
      {"scheduler_scan_concurrency", scheduler_scan_concurrency},
      {"schedule_reap_workers", schedule_reap_workers},
      {"schedule_reap_ops_per_sec", schedule_reap_ops_per_sec},
  }));
  if (json) {
    json->push_back('\n');
  }
  return json;
}

StartupLog make_startup_log(const Config& config, std::int64_t day_seconds, std::string ns,
                            std::vector<std::uint32_t> ingress_ids) {
  return StartupLog{
      .day_seconds = day_seconds,
      .ns = std::move(ns),
      .worker_count = config.worker_count,
      .ingress_ids = std::move(ingress_ids),
      .transition_socket = config.transition_socket,
      .transition_lane_size = config.transition_lane_size,
      .transition_lane_capacity = config.transition_lane_capacity,
      .policy = config.policy,
      .dispatch_rate_per_sec = config.dispatch_rate_per_sec,
      .transitiond_breaker_failures = config.transitiond_breaker_failures,
      .holdoff_max_entries = config.holdoff_max_entries,
      .drop_log_full_per_interval = config.drop_log_full_per_interval,
      .agent_shard_count = config.agent_shard_count,
      .agent_shard_index = config.agent_shard_index,
      .scheduler_scan_concurrency = config.scheduler_scan_concurrency,
      .schedule_reap_workers = config.schedule_reap_workers,
      .schedule_reap_ops_per_sec = config.schedule_reap_ops_per_sec,
  };
}

JitterSource make_jitter(std::uint64_t seed) {
  struct State {
    std::mutex mutex;
    std::mt19937_64 rng;

    explicit State(std::uint64_t s) : rng(s) {}
  };

  auto state = std::make_shared<State>(seed);
  return [state]() {
    const std::scoped_lock lock(state->mutex);
    // Keep the top 53 bits of mt19937_64 output to produce a uniform double in [0, 1).
    return static_cast<double>(state->rng() >> 11) * 0x1p-53;
  };
}

JitterSource make_jitter() {
  std::random_device rd;
  const auto now =
      static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
  const auto hi = static_cast<std::uint64_t>(rd()) << 32U;
  const auto lo = static_cast<std::uint64_t>(rd());
  return make_jitter(hi ^ lo ^ now);
}

DispatchGuard build_dispatch_guard(const Config& config, Clock& clock, Metrics& metrics,
                                   JitterSource jitter) {
  DispatchGuard result;
  if (config.dispatch_rate_per_sec > 0) {
    result.limiter =
        std::make_unique<Limiter>(static_cast<int>(config.dispatch_rate_per_sec), clock);
  }
  if (config.transitiond_breaker_failures > 0) {
    const auto failures = static_cast<int>(config.transitiond_breaker_failures);
    auto source = jitter ? jitter : make_jitter();
    Backoff backoff{config.transitiond_breaker_open_base(), config.transitiond_breaker_open_max(),
                    std::move(source)};
    result.breaker = std::make_unique<Breaker>(failures, std::move(backoff), clock, metrics);
  }
  if (config.holdoff_max_entries > 0) {
    const auto capacity = static_cast<std::size_t>(config.holdoff_max_entries);
    auto source = jitter ? std::move(jitter) : make_jitter();
    Backoff backoff{config.holdoff_base(), config.holdoff_max(), std::move(source)};
    result.holdoff = std::make_unique<Holdoff>(capacity, std::move(backoff), clock, metrics);
  }
  result.drop_log = std::make_unique<DropLogLimiter>(
      config.drop_log_interval_ms,
      static_cast<std::uint64_t>(std::max<std::int64_t>(0, config.drop_log_full_per_interval)),
      metrics);
  return result;
}

Result<ScanAndReaper> build_scan_and_reaper(const Config& config,
                                            const ScheduleStoreFactory& make_store, Clock& clock,
                                            Metrics& metrics, Logger* logger,
                                            ThreadStarter thread_starter) {
  ScanAndReaper result;
  const auto scan_count = std::max<std::int64_t>(0, config.scheduler_scan_concurrency);
  result.scan_stores.reserve(static_cast<std::size_t>(scan_count));
  for (std::int64_t i = 0; i < scan_count; ++i) {
    auto store = open_schedule_store(make_store);
    if (!store) {
      return std::unexpected(store.error());
    }
    result.scan_stores.push_back(std::move(*store));
  }

  // Reaper stores are opened only when reaping is enabled so callers avoid unused RADOS contexts.
  const auto reap_count = std::max<std::int64_t>(0, config.schedule_reap_workers);
  if (reap_count == 0) {
    return result;
  }

  std::vector<std::unique_ptr<ScheduleStore>> reap_stores;
  reap_stores.reserve(static_cast<std::size_t>(reap_count));
  for (std::int64_t i = 0; i < reap_count; ++i) {
    auto store = open_schedule_store(make_store);
    if (!store) {
      return std::unexpected(store.error());
    }
    reap_stores.push_back(std::move(*store));
  }

  if (config.schedule_reap_ops_per_sec > 0) {
    result.reap_limiter =
        std::make_unique<Limiter>(static_cast<int>(config.schedule_reap_ops_per_sec), clock);
  }
  result.reaper = std::make_unique<Reaper>(ReaperOptions{
      .stores = std::move(reap_stores),
      .capacity =
          static_cast<std::size_t>(std::max<std::int64_t>(1, config.schedule_reap_queue_capacity)),
      .limiter = result.reap_limiter.get(),
      .metrics = &metrics,
      .logger = logger,
      .clock = logger != nullptr ? &clock : nullptr,
      .thread_starter = std::move(thread_starter),
  });
  return result;
}

}  // namespace tiering::agent
