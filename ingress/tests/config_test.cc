// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/ingress/config.h"

#include <gtest/gtest.h>
#include <stdlib.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <stdexcept>
#include <string>
#include <string_view>

#include "tiering/error.h"

namespace tiering::ingress {
namespace {

class TempDir {
 public:
  explicit TempDir(std::string_view prefix) {
    std::string tmpl =
        (std::filesystem::temp_directory_path() / (std::string(prefix) + "-XXXXXX")).string();
    char* created = ::mkdtemp(tmpl.data());
    if (created == nullptr) {
      throw std::runtime_error("mkdtemp failed");
    }
    path_ = created;
  }

  ~TempDir() {
    if (!path_.empty()) {
      std::filesystem::remove_all(path_);
    }
  }

  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;
  TempDir(TempDir&&) = delete;
  TempDir& operator=(TempDir&&) = delete;

  const std::filesystem::path& path() const noexcept { return path_; }

 private:
  std::filesystem::path path_;
};

void write_file(const std::filesystem::path& path, std::string_view content) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out.write(content.data(), static_cast<std::streamsize>(content.size()));
  ASSERT_TRUE(out.good());
}

TEST(Config, ParsesValidAndRejectsInvalidIngressIds) {
  const struct {
    std::string_view input;
    std::uint32_t expected;
  } valid[] = {
      {"1", 1},
      {"12\n", 12},
      {"4294967295", 4294967295U},
      {"987654\n", 987654U},
  };

  for (const auto& tc : valid) {
    const auto got = parse_ingress_id(tc.input);
    ASSERT_TRUE(got.has_value()) << tc.input;
    EXPECT_EQ(*got, tc.expected);
  }

  const std::string_view invalid[] = {
      "",
      "\n",
      "0",
      "01",
      " 12",
      "12 ",
      "12\r\n",
      "12\n34",
      "-5",
      "+5",
      "abc",
      "4294967296",
      "12345678901234567890123456789012345678901234567890123456789012345",
  };
  for (const std::string_view in : invalid) {
    const auto got = parse_ingress_id(in);
    ASSERT_FALSE(got.has_value()) << in;
    EXPECT_EQ(got.error().kind, ErrorKind::kInvalid);
  }
}

TEST(Config, RejectsUnknownFields) {
  const auto res = parse_config(R"({
    "socket_path": "/run/rgw-tiering/access.sock",
    "unknown_field": "disallowed"
  })");
  ASSERT_FALSE(res.has_value());
  EXPECT_EQ(res.error().kind, ErrorKind::kInvalid);
}

TEST(Config, RejectsTrailingGarbage) {
  const auto res = parse_config(R"({"socket_path": "/run/rgw-tiering/access.sock"} extra_garbage)");
  ASSERT_FALSE(res.has_value());
  EXPECT_EQ(res.error().kind, ErrorKind::kInvalid);
}

TEST(Config, RejectsWrongCaseDuplicateKeysNullAndInvalidUtf8) {
  EXPECT_FALSE(parse_config(R"({"Socket_Path": "/run/a.sock"})").has_value());
  EXPECT_FALSE(
      parse_config(R"({"socket_path": "/run/a.sock", "socket_path": "/run/b.sock"})").has_value());
  EXPECT_FALSE(parse_config(R"({"socket_path": null})").has_value());
  const std::string bad_utf8 = std::string("{\"ceph_cluster\": \"") + "\xff\xfe" + "\"}";
  EXPECT_FALSE(parse_config(bad_utf8).has_value());
}

TEST(Config, ValidatesFieldRangesAndPaths) {
  Config cfg;
  ASSERT_TRUE(cfg.validate().has_value());

  cfg.worker_shard_cnt = 0;
  EXPECT_FALSE(cfg.validate().has_value());
  cfg.worker_shard_cnt = 257;
  EXPECT_FALSE(cfg.validate().has_value());
  cfg.worker_shard_cnt = 4;

  cfg.max_identity_bytes = 0;
  EXPECT_FALSE(cfg.validate().has_value());
  cfg.max_identity_bytes = 4097;
  EXPECT_FALSE(cfg.validate().has_value());
  cfg.max_identity_bytes = 4096;

  cfg.active_max_identity_bytes = 1024;
  EXPECT_FALSE(cfg.validate().has_value());
  cfg.active_max_identity_bytes = 4194304;

  cfg.batch_max_bytes = 1024;
  EXPECT_FALSE(cfg.validate().has_value());
  cfg.batch_max_bytes = 1048576;

  cfg.event_queue_capacity = 0;
  EXPECT_FALSE(cfg.validate().has_value());
  cfg.event_queue_capacity = 1024;

  cfg.flush_queue_capacity = 0;
  EXPECT_FALSE(cfg.validate().has_value());
  cfg.flush_queue_capacity = 1;

  cfg.active_max_keys = 0;
  EXPECT_FALSE(cfg.validate().has_value());
  cfg.active_max_keys = 4096;

  cfg.batch_max_keys = 0;
  EXPECT_FALSE(cfg.validate().has_value());
  cfg.batch_max_keys = 256;

  cfg.state_pool.clear();
  EXPECT_FALSE(cfg.validate().has_value());
  cfg.state_pool = "tiering-state";

  cfg.counter_pool.clear();
  EXPECT_FALSE(cfg.validate().has_value());
  cfg.counter_pool = "tiering-cnt";

  cfg.schedule_pool.clear();
  EXPECT_FALSE(cfg.validate().has_value());
  cfg.schedule_pool = "tiering-schedule";

  cfg.ceph_cluster.clear();
  EXPECT_FALSE(cfg.validate().has_value());
  cfg.ceph_cluster = "ceph";

  cfg.ceph_conf = "relative.conf";
  EXPECT_FALSE(cfg.validate().has_value());
  cfg.ceph_conf = "/etc/ceph/ceph.conf";

  cfg.base_namespace.clear();
  EXPECT_FALSE(cfg.validate().has_value());
  cfg.base_namespace = "INVALID_UPPER";
  EXPECT_FALSE(cfg.validate().has_value());
  cfg.base_namespace = "-invalid-leading-dash";
  EXPECT_FALSE(cfg.validate().has_value());
  cfg.base_namespace = "tiering-v1";

  cfg.ceph_identity = "CHANGE-ME";
  EXPECT_FALSE(cfg.validate().has_value());
  cfg.ceph_identity.clear();

  cfg.keyring_path = "CHANGE-ME";
  EXPECT_FALSE(cfg.validate().has_value());
  cfg.keyring_path.clear();

  cfg.ingress_id_file = "relative-id";
  EXPECT_FALSE(cfg.validate().has_value());
  cfg.ingress_id_file = "/etc/rgw-tiering/ingress-id";

  cfg.lock_path = "relative.lock";
  EXPECT_FALSE(cfg.validate().has_value());
  cfg.lock_path = "/run/rgw-tiering/ingress.lock";

  cfg.socket_path = "relative.sock";
  EXPECT_FALSE(cfg.validate().has_value());
  cfg.socket_path = "/" + std::string(kMaxUnixSocketPathLength - 1, 'a');
  EXPECT_FALSE(cfg.validate().has_value());
  cfg.socket_path = "/" + std::string(kMaxUnixSocketPathLength - 2, 'a');
  EXPECT_TRUE(cfg.validate().has_value());
  cfg.socket_path = "/run/rgw-tiering/access.sock";

  cfg.handoff_max_attempts = 0;
  EXPECT_FALSE(cfg.validate().has_value());
  cfg.handoff_max_attempts = 100;
  cfg.handoff_max_elapsed_ms = 0;
  EXPECT_FALSE(cfg.validate().has_value());
  cfg.handoff_max_elapsed_ms = 60000;

  cfg.control_max_attempts = 0;
  EXPECT_FALSE(cfg.validate().has_value());
  cfg.control_max_attempts = 5;
  cfg.control_max_elapsed_ms = -100;
  EXPECT_FALSE(cfg.validate().has_value());
  cfg.control_max_elapsed_ms = 10000;

  cfg.counter_read_max_attempts = 0;
  EXPECT_FALSE(cfg.validate().has_value());
  cfg.counter_read_max_attempts = 5;
  cfg.counter_read_max_elapsed_ms = 0;
  EXPECT_FALSE(cfg.validate().has_value());
  cfg.counter_read_max_elapsed_ms = 10000;

  cfg.counter_set_max_attempts = 0;
  EXPECT_FALSE(cfg.validate().has_value());
  cfg.counter_set_max_attempts = 5;
  cfg.counter_set_max_elapsed_ms = 0;
  EXPECT_FALSE(cfg.validate().has_value());
  cfg.counter_set_max_elapsed_ms = 10000;

  cfg.schedule_max_attempts = 0;
  EXPECT_FALSE(cfg.validate().has_value());
  cfg.schedule_max_attempts = 3;
  cfg.schedule_max_elapsed_ms = 0;
  EXPECT_FALSE(cfg.validate().has_value());
  cfg.schedule_max_elapsed_ms = 10000;

  cfg.shutdown_grace_ms = 0;
  EXPECT_FALSE(cfg.validate().has_value());
  cfg.shutdown_grace_ms = 10000;

  EXPECT_EQ(cfg.flush_interval(), std::chrono::milliseconds(5000));
  EXPECT_EQ(cfg.shutdown_grace(), std::chrono::milliseconds(10000));
  EXPECT_EQ(cfg.retry_base(), std::chrono::milliseconds(100));
  EXPECT_EQ(cfg.retry_max(), std::chrono::milliseconds(5000));
  EXPECT_EQ(Config{}.handoff_max_attempts, 100);
  EXPECT_EQ(Config{}.handoff_max_elapsed(), std::chrono::milliseconds(60000));
  EXPECT_EQ(cfg.control_max_elapsed(), std::chrono::milliseconds(10000));
  EXPECT_EQ(cfg.counter_read_max_elapsed(), std::chrono::milliseconds(10000));
  EXPECT_EQ(cfg.counter_set_max_elapsed(), std::chrono::milliseconds(10000));
  EXPECT_EQ(cfg.schedule_max_elapsed(), std::chrono::milliseconds(10000));
}

TEST(Config, RejectsDurationOverflowAndOrderingViolations) {
  Config cfg;

  cfg.flush_interval_ms = kMaxSafeMs;
  EXPECT_TRUE(cfg.validate().has_value());
  cfg.flush_interval_ms = kMaxSafeMs + 1;
  EXPECT_FALSE(cfg.validate().has_value());
  cfg.flush_interval_ms = 5000;

  cfg.retry_base_ms = -10;
  EXPECT_FALSE(cfg.validate().has_value());
  cfg.retry_base_ms = 100;

  cfg.retry_max_ms = 50;
  EXPECT_FALSE(cfg.validate().has_value());
  cfg.retry_max_ms = 5000;

  cfg.rados_osd_op_timeout_seconds = -1;
  EXPECT_FALSE(cfg.validate().has_value());
  cfg.rados_osd_op_timeout_seconds = kMaxSafeSeconds + 1;
  EXPECT_FALSE(cfg.validate().has_value());
  cfg.rados_osd_op_timeout_seconds = 0;

  cfg.rados_mon_op_timeout_seconds = -1;
  EXPECT_FALSE(cfg.validate().has_value());
  cfg.rados_mon_op_timeout_seconds = kMaxSafeSeconds + 1;
  EXPECT_FALSE(cfg.validate().has_value());
  cfg.rados_mon_op_timeout_seconds = 5;
}

TEST(Config, ValidatesCounterCasConflictMaxAttempts) {
  const auto absent = parse_config(R"({"socket_path": "/run/test.sock"})");
  ASSERT_TRUE(absent.has_value());
  EXPECT_EQ(absent->counter_cas_conflict_max_attempts, 5);

  Config cfg;
  cfg.counter_cas_conflict_max_attempts = 0;
  EXPECT_FALSE(cfg.validate().has_value());

  cfg.counter_cas_conflict_max_attempts = 101;
  EXPECT_FALSE(cfg.validate().has_value());

  cfg.counter_cas_conflict_max_attempts = 1;
  EXPECT_TRUE(cfg.validate().has_value());

  cfg.counter_cas_conflict_max_attempts = 100;
  EXPECT_TRUE(cfg.validate().has_value());
}

TEST(Config, ValidatesControlPoolDefaultAndDistinctness) {
  const auto defaulted = parse_config(R"({"socket_path": "/run/test.sock"})");
  ASSERT_TRUE(defaulted.has_value());
  EXPECT_EQ(defaulted->control_pool, "tiering-control");

  Config cfg;
  cfg.control_pool.clear();
  EXPECT_FALSE(cfg.validate().has_value());

  cfg.control_pool = cfg.state_pool;
  EXPECT_FALSE(cfg.validate().has_value());

  cfg.control_pool = cfg.counter_pool;
  EXPECT_FALSE(cfg.validate().has_value());

  cfg.control_pool = cfg.schedule_pool;
  EXPECT_FALSE(cfg.validate().has_value());

  cfg.control_pool = "ctl-x";
  EXPECT_TRUE(cfg.validate().has_value());

  const auto custom = parse_config(R"({"control_pool": "ctl-x"})");
  ASSERT_TRUE(custom.has_value());
  EXPECT_EQ(custom->control_pool, "ctl-x");
}

TEST(Config, Accepts64BitByteAndEntryLimits) {
  const auto res = parse_config(R"({
    "event_queue_capacity": 4294967296,
    "flush_queue_capacity": 4294967296,
    "active_max_keys": 4294967296,
    "active_max_identity_bytes": 4294967296,
    "batch_max_keys": 4294967296,
    "batch_max_bytes": 4294967296
  })");
  ASSERT_TRUE(res.has_value());
  EXPECT_EQ(res->event_queue_capacity, 4294967296LL);
  EXPECT_EQ(res->flush_queue_capacity, 4294967296LL);
  EXPECT_EQ(res->active_max_keys, 4294967296LL);
  EXPECT_EQ(res->active_max_identity_bytes, 4294967296LL);
  EXPECT_EQ(res->batch_max_keys, 4294967296LL);
  EXPECT_EQ(res->batch_max_bytes, 4294967296LL);
}

TEST(Config, LoadsConfigAndIngressIdFromFiles) {
  TempDir tmp("ingress-cfg");
  const auto conf_path = tmp.path() / "config.json";
  const auto id_path = tmp.path() / "ingress-id";

  write_file(id_path, "42\n");
  write_file(conf_path, std::string(R"({"ingress_id_file": ")") + id_path.string() +
                            R"(", "worker_shard_cnt": 8})");

  auto cfg = load_config(conf_path);
  ASSERT_TRUE(cfg.has_value());
  EXPECT_EQ(cfg->worker_shard_cnt, 8);
  ASSERT_TRUE(cfg->load_ingress_id().has_value());
  EXPECT_EQ(cfg->ingress_id, 42U);

  write_file(id_path, std::string(kMaxIngressIdFileBytes + 1, '1'));
  EXPECT_FALSE(cfg->load_ingress_id().has_value());
}

}  // namespace
}  // namespace tiering::ingress
