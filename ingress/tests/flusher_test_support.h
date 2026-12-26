// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "pipeline_test_support.h"
#include "tiering/bucket_control.h"
#include "tiering/fake_clock.h"
#include "tiering/fake_pools.h"
#include "tiering/identity.h"
#include "tiering/ingress/config.h"
#include "tiering/ingress/control_cache.h"
#include "tiering/ingress/flusher.h"
#include "tiering/ingress/metrics.h"
#include "tiering/rados_names.h"
#include "tiering/storage_key.h"
#include "tiering/store.h"

namespace tiering::ingress {

using test::kStart;

struct TestHarness {
  FakePools pools;
  std::unique_ptr<FakeStore<ControlStore>> control = pools.control();
  std::unique_ptr<FakeStore<CounterStore>> counter = pools.counter();
  std::unique_ptr<FakeStore<ScheduleStore>> schedule = pools.schedule();
  FakeClock clock{kStart};
  Metrics metrics;
  ControlCache cache{clock, metrics};
  Config cfg;

  explicit TestHarness(std::uint32_t ingress_id = 1) {
    cfg.ingress_id = ingress_id;
    cfg.day_seconds = kDefaultDaySeconds;
    cfg.retry_base_ms = 1;
    cfg.retry_max_ms = 5;
  }

  Flusher make_flusher(int worker_id = 0, std::uint64_t seed = 1) {
    return Flusher(worker_id, cfg, *control, *counter, *schedule, cache, metrics, clock, seed);
  }
};

inline void seed_control(FakePools& pools, const BucketId& bucket, const BucketControl& ctrl) {
  const auto fields = format_bucket_control(ctrl);
  ASSERT_TRUE(fields.has_value());
  const std::string oid = control_oid(bucket.tenant, bucket.instance);
  for (const auto& [k, v] : *fields) {
    pools.set(FakePool::Control, oid, k, v);
  }
}

inline void seed_active(FakePools& pools, const BucketId& bucket, const std::string& name,
                        std::uint64_t num_shards = 65536, std::uint64_t shard_version = 0) {
  seed_control(pools, bucket,
               BucketControl{
                   .bucket_name = name,
                   .shard_version = shard_version,
                   .num_shards = num_shards,
                   .reshard_status = std::string(kControlStatusActive),
                   .target_num_shards = num_shards,
                   .deleted_day = std::nullopt,
               });
}

inline std::string make_key(std::string_view name) {
  const auto key = build_storage_key(name, 'u', "");
  EXPECT_TRUE(key.has_value());
  return key.value_or("");
}

inline std::int64_t get_counter(const FakePools& pools, std::string_view oid,
                                std::string_view key) {
  const auto raw = pools.get(FakePool::Counter, oid, key);
  if (!raw.has_value()) {
    return 0;
  }
  const auto parsed = parse_canonical_int64(*raw);
  EXPECT_TRUE(parsed.has_value()) << "raw counter not canonical: " << *raw;
  return parsed.value_or(0);
}

}  // namespace tiering::ingress
