// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/agent/config.h"

#include <gtest/gtest.h>
#include <stdlib.h>
#include <unistd.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "tiering/error.h"
#include "tiering/policy.h"

namespace tiering::agent {
namespace {
using Json = nlohmann::json;

// Go example files with local paths substituted before loading.
Json example() {
  return Json::parse(R"({
  "ceph_cluster": "ceph",
  "ceph_conf": "/dev/null",
  "ceph_identity": "client.rgw-tiering-agent",
  "keyring_path": "/dev/null",
  "rados_osd_op_timeout_seconds": 30,
  "rados_mon_op_timeout_seconds": 5,
  "state_pool": "tiering-state",
  "control_pool": "tiering-control",
  "counter_pool": "tiering-cnt",
  "schedule_pool": "tiering-schedule",
  "base_namespace": "tiering-v1",
  "ingress_ids_file": "/dev/null",
  "transition_socket": "/var/run/rgw-tiering/transition.sock",
  "transition_dial_timeout_ms": 5000,
  "discover_rpc_timeout_ms": 10000,
  "transition_rpc_timeout_ms": 1800000,
  "lease_ms": 3600000,
  "transition_max_attempts": 3,
  "transition_requeue_delay_ms": 60000,
  "transition_lane_size": 1,
  "transition_lane_capacity": 64,
  "retry_base_ms": 200,
  "retry_max_ms": 5000,
  "worker_count": 2,
  "queue_capacity": 64,
  "scheduler_tick_ms": 60000,
  "scheduler_relist_interval_ms": 0,
  "schedule_page_size": 256,
  "close_grace_ms": 600000,
  "reconcile_ops_per_sec": 100,
  "metrics_interval_ms": 10000,
  "shutdown_grace_ms": 30000,
  "gc_after_days": 1,
  "gc_spread_days": 7,
  "dispatch_rate_per_sec": 200,
  "transitiond_breaker_failures": 5,
  "transitiond_breaker_open_base_ms": 1000,
  "transitiond_breaker_open_max_ms": 60000,
  "holdoff_base_ms": 10000,
  "holdoff_max_ms": 600000,
  "holdoff_max_entries": 100000,
  "drop_log_interval_ms": 60000,
  "drop_log_full_per_interval": 20,
  "scheduler_scan_concurrency": 8,
  "schedule_reap_workers": 4,
  "schedule_reap_ops_per_sec": 100,
  "schedule_reap_queue_capacity": 262144,
  "agent_shard_count": 1,
  "agent_shard_index": 0,
  "policy": {
    "ewma_alpha": 0.5,
    "tiers": [
      {
        "storage_class": "STANDARD",
        "also_matches": [],
        "min_score": 1.0
      },
      {
        "storage_class": "COLD",
        "also_matches": [],
        "min_score": 0.25
      },
      {
        "storage_class": "GLACIER",
        "also_matches": [],
        "min_score": 0.0
      }
    ],
    "min_object_size_bytes": 0,
    "defer_days": 1,
    "max_eval_horizon_days": 365
  }
})");
}

Json vstart() {
  return Json::parse(R"({
  "ceph_cluster": "ceph",
  "ceph_conf": "/dev/null",
  "ceph_identity": "client.rgw-tier-helper",
  "keyring_path": "/dev/null",
  "rados_osd_op_timeout_seconds": 30,
  "rados_mon_op_timeout_seconds": 5,
  "state_pool": "tiering-state",
  "control_pool": "tiering-control",
  "counter_pool": "tiering-cnt",
  "schedule_pool": "tiering-schedule",
  "base_namespace": "tiering-v1",
  "ingress_ids_file": "/dev/null",
  "transition_socket": "/tmp/transition.sock",
  "transition_dial_timeout_ms": 2000,
  "discover_rpc_timeout_ms": 10000,
  "transition_rpc_timeout_ms": 300000,
  "lease_ms": 330000,
  "transition_max_attempts": 3,
  "transition_requeue_delay_ms": 60000,
  "transition_lane_size": 2,
  "transition_lane_capacity": 64,
  "retry_base_ms": 100,
  "retry_max_ms": 1000,
  "worker_count": 2,
  "queue_capacity": 64,
  "scheduler_tick_ms": 5000,
  "schedule_page_size": 256,
  "close_grace_ms": 10000,
  "reconcile_ops_per_sec": 1000,
  "gc_after_days": 1,
  "gc_spread_days": 1,
  "metrics_interval_ms": 5000,
  "shutdown_grace_ms": 10000,
  "policy": {
    "ewma_alpha": 0.5,
    "tiers": [
      {
        "storage_class": "STANDARD",
        "also_matches": [],
        "min_score": 1.0
      },
      {
        "storage_class": "COLD",
        "also_matches": [],
        "min_score": 0.25
      },
      {
        "storage_class": "GLACIER",
        "also_matches": [],
        "min_score": 0
      }
    ],
    "min_object_size_bytes": 0,
    "defer_days": 1,
    "max_eval_horizon_days": 3650
  }
})");
}

class AgentConfig : public testing::Test {
 protected:
  std::filesystem::path path;
  Json base = example();

  void SetUp() override {
    char name[] = "/tmp/agent-config-XXXXXX";
    const int fd = mkstemp(name);
    ASSERT_GE(fd, 0);
    path = name;
    ASSERT_EQ(close(fd), 0);
    for (const auto& range : config_detail::kRanges) {
      base.erase(std::string(range.name));
    }
    base.erase("base_namespace");
    base.erase("ceph_cluster");
  }

  void TearDown() override {
    std::error_code ec;
    std::filesystem::remove(path, ec);
  }

  void write(std::string_view text) {
    std::ofstream file(path);
    file << text;
    file.close();
    ASSERT_TRUE(file);
  }

  Result<Config> load(const Json& doc) {
    write(doc.dump());
    return load_config(path);
  }

  void reject(const Json& doc, std::string_view message) {
    const auto result = load(doc);
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().kind, ErrorKind::kInvalid);
    EXPECT_TRUE(result.error().message.contains(message)) << result.error().message;
  }
};

TEST_F(AgentConfig, MatchesGoExamplesAndDefaults) {
  const auto defaults = load(base);
  ASSERT_TRUE(defaults) << defaults.error().message;
  const auto ex = example();
  const auto vs = vstart();
  const auto normal = load(ex);
  const auto local = load(vs);
  ASSERT_TRUE(normal);
  ASSERT_TRUE(local);
  for (const auto& range : config_detail::kRanges) {
    const std::string name(range.name);
    SCOPED_TRACE(name);
    const auto expected = ex.at(name).get<std::int64_t>();
    EXPECT_EQ((*defaults).*range.member, expected);
    EXPECT_EQ((*normal).*range.member, expected);
    EXPECT_EQ((*local).*range.member, vs.value(name, expected));
  }
  EXPECT_EQ(defaults->ceph_cluster, "ceph");
  EXPECT_EQ(defaults->base_namespace, "tiering-v1");
  EXPECT_EQ(normal->ceph_identity, "client.rgw-tiering-agent");
  EXPECT_EQ(local->ceph_identity, "client.rgw-tier-helper");
  const Policy policy{
      0.5, {{"STANDARD", {}, 1}, {"COLD", {}, 0.25}, {"GLACIER", {}, 0}}, 0, 1, 365};
  EXPECT_EQ(normal->policy, policy);
  EXPECT_EQ(local->policy.max_eval_horizon_days, 3650);
}

TEST_F(AgentConfig, ChecksEveryNumericBoundaryAndType) {
  for (const auto& range : config_detail::kRanges) {
    const std::string name(range.name);
    SCOPED_TRACE(name);
    auto doc = base;
    // Leave room for both endpoints of each coupled range.
    doc.update(Json::parse(R"({"lease_ms":86400000,"transition_rpc_timeout_ms":1000,
"discover_rpc_timeout_ms":100,"transition_requeue_delay_ms":1000,
"retry_base_ms":1,"retry_max_ms":600000,"transitiond_breaker_open_base_ms":100,
"transitiond_breaker_open_max_ms":3600000,"holdoff_base_ms":1000,
"holdoff_max_ms":86400000,"agent_shard_count":65536})"));
    for (auto value : {range.minimum, range.maximum}) {
      doc[name] = value;
      const auto result = load(doc);
      if (name == "transition_rpc_timeout_ms" && value == 86400000) {
        // A full-day timeout leaves no legal lease.
        EXPECT_FALSE(result);
        doc[name] = value - 1;
        ASSERT_TRUE(load(doc));
      } else {
        ASSERT_TRUE(result) << result.error().message;
        EXPECT_EQ((*result).*range.member, value);
      }
    }
    const Json invalid[] = {range.minimum - 1, static_cast<std::uint64_t>(range.maximum) + 1, "1",
                            1.5, nullptr};
    for (const auto& value : invalid) {
      doc[name] = value;
      reject(doc, value.is_null() ? "null" : name);
      if (value.is_null() || value.is_string() || value.is_number_float() || range.for_mode) {
        EXPECT_FALSE(load_mode_config(path));
      }
    }
  }
}

TEST_F(AgentConfig, ChecksLeaseAndDayLength) {
  auto cfg = load(base);
  ASSERT_TRUE(cfg);
  base["lease_ms"] = 10000;
  base["transition_rpc_timeout_ms"] = 10000;
  EXPECT_FALSE(load(base));
  cfg->close_grace_ms = 10000;
  cfg->scheduler_tick_ms = 60001;
  EXPECT_FALSE(validate_day_seconds(*cfg, 60));
  cfg->scheduler_tick_ms = 60000;
  for (auto grace : {60000, 999}) {
    cfg->close_grace_ms = grace;
    EXPECT_FALSE(validate_day_seconds(*cfg, 60));
  }
  cfg->close_grace_ms = 10000;
  EXPECT_TRUE(validate_day_seconds(*cfg, 60));
  EXPECT_FALSE(validate_day_seconds(*cfg, 0));
  EXPECT_FALSE(validate_day_seconds(*cfg, 86401));
  cfg->lease_ms = cfg->transition_rpc_timeout_ms;
  EXPECT_FALSE(validate_day_seconds(*cfg, 60));
  cfg->transition_rpc_timeout_ms = 1000;
  cfg->lease_ms = cfg->discover_rpc_timeout_ms;
  EXPECT_FALSE(validate_day_seconds(*cfg, 60));
}

TEST_F(AgentConfig, BothLoadersRejectMalformedDocuments) {
  for (auto key : {"base_namespace", "ceph_cluster", "unknown_field"}) {
    auto doc = base;
    doc[key] = "";
    EXPECT_FALSE(load(doc));
    EXPECT_FALSE(load_mode_config(path));
  }
  for (auto suffix : {"]", "{}", "  \n\t \r\n  "}) {
    write(base.dump() + suffix);
    const bool valid = suffix[0] == ' ';
    EXPECT_EQ(load_config(path).has_value(), valid);
    EXPECT_EQ(load_mode_config(path).has_value(), valid);
  }
  for (auto field : {"/policy", "/policy/tiers/0/min_score", "/worker_count"}) {
    auto doc = base;
    doc[Json::json_pointer(field)] = nullptr;
    EXPECT_FALSE(load(doc));
    EXPECT_FALSE(load_mode_config(path));
  }
  base["policy"]["tiers"][0]["typo"] = 1;
  EXPECT_FALSE(load(base));
  EXPECT_FALSE(load_mode_config(path));
}

TEST_F(AgentConfig, ModeOnlyChecksConnectionStateAndNamespace) {
  base.erase("policy");
  EXPECT_FALSE(load(base));
  EXPECT_TRUE(load_mode_config(path));
  base.erase("counter_pool");
  base.erase("schedule_pool");
  base.erase("control_pool");
  base.erase("transition_socket");
  base.erase("ingress_ids_file");
  base["worker_count"] = 0;
  base["policy"] = Json::object();
  write(base.dump());
  EXPECT_TRUE(load_mode_config(path));
  for (auto key : {"ceph_conf", "keyring_path", "state_pool", "ceph_identity", "base_namespace"}) {
    auto doc = base;
    doc[key] = "";
    write(doc.dump());
    EXPECT_FALSE(load_mode_config(path));
  }
}

TEST_F(AgentConfig, ChecksFilesSocketAndPolicyBeforeStartup) {
  for (auto key : {"ceph_conf", "keyring_path", "ingress_ids_file"}) {
    auto doc = base;
    doc[key] = path.string() + "/missing";
    reject(doc, doc.at(key).get<std::string>());
    EXPECT_EQ(load_mode_config(path).has_value(), std::string_view(key) == "ingress_ids_file");
  }
  auto doc = base;
  doc["transition_socket"] = "relative.sock";
  reject(doc, "transition_socket");
  doc = base;
  doc["policy"]["ewma_alpha"] = 1;
  reject(doc, "ewma_alpha");
  EXPECT_TRUE(load_mode_config(path));
  doc["policy"]["tiers"][0]["also_matches"] = 1;
  EXPECT_FALSE(load(doc));
  EXPECT_FALSE(load_mode_config(path));
}

TEST_F(AgentConfig, RequiresSeparateControlPool) {
  auto valid = load(base);
  ASSERT_TRUE(valid);
  EXPECT_EQ(valid->control_pool, "tiering-control");
  base.erase("control_pool");
  reject(base, "control_pool is required");
  EXPECT_TRUE(load_mode_config(path));
  base["control_pool"] = "";
  reject(base, "control_pool is required");
  for (auto key : {"state_pool", "counter_pool", "schedule_pool"}) {
    base["control_pool"] = base.at(key);
    reject(base, "control_pool must differ");
  }
}

TEST_F(AgentConfig, EnforcesRelativeLimitsAndRelistGap) {
  for (int delay : {999, 3600000}) {
    base["transition_requeue_delay_ms"] = delay;
    reject(base, "transition_requeue_delay_ms must be 1000..lease_ms-1");
  }
  base["transition_requeue_delay_ms"] = 3599999;
  auto cfg = load(base);
  ASSERT_TRUE(cfg);
  EXPECT_EQ(cfg->transition_requeue_delay().count(), 3599999);
  base["scheduler_relist_interval_ms"] = 999;
  reject(base, "scheduler_relist_interval_ms must be 0 or 1000..86400000");
  base["scheduler_relist_interval_ms"] = 1000;
  cfg = load(base);
  ASSERT_TRUE(cfg);
  EXPECT_EQ(cfg->scheduler_relist_interval().count(), 1000);
  for (int count : {1, 4}) {
    auto doc = base;
    doc["agent_shard_count"] = count;
    doc["agent_shard_index"] = count;
    reject(doc, "agent_shard_index must be 0..agent_shard_count-1");
  }
  for (auto patch :
       {R"({"retry_base_ms":200,"retry_max_ms":199})",
        R"({"transitiond_breaker_open_base_ms":2000,"transitiond_breaker_open_max_ms":1500})",
        R"({"holdoff_base_ms":20000,"holdoff_max_ms":15000})"}) {
    auto doc = base;
    doc.update(Json::parse(patch));
    EXPECT_FALSE(load(doc));
  }
}

TEST_F(AgentConfig, ReadsOrderedCanonicalIngressIds) {
  write("\n\t# comment\n 1\n  42\r\n\n # another\n4294967295\n\u30002\u00a0");
  const auto ids = parse_ingress_ids(path);
  ASSERT_TRUE(ids);
  EXPECT_EQ(*ids, (std::vector<std::uint32_t>{1, 42, 4294967295U, 2}));
  for (auto text : {"1\n2\n1\n", "0\n", "01\n", "# only comments\n\n  \n", "", "4294967296", "+1",
                    "1 # note", "-1"}) {
    write(text);
    EXPECT_FALSE(parse_ingress_ids(path));
  }
  write(std::string("1\0", 2));
  EXPECT_FALSE(parse_ingress_ids(path));
  for (auto suffix : {"", "\n"}) {
    write("1\n#" + std::string(65534, 'x') + suffix);
    EXPECT_TRUE(parse_ingress_ids(path));
    write("1\n#" + std::string(65535, 'x') + suffix);
    EXPECT_FALSE(parse_ingress_ids(path));
  }
}
}  // namespace
}  // namespace tiering::agent
