// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <gtest/gtest.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tiering/access_event.h"
#include "tiering/clock.h"
#include "tiering/error.h"
#include "tiering/identity.h"
#include "tiering/ingress/config.h"
#include "tiering/ingress/metrics.h"
#include "tiering/ingress/pipeline.h"

namespace tiering::ingress::test {

using namespace std::chrono_literals;

inline constexpr WallTime kStart{1'700'000'000s};
inline constexpr std::chrono::seconds kWaitTimeout = 5s;

class ShortTempDir {
 public:
  explicit ShortTempDir(std::string_view tag) {
    std::string tmpl = "/tmp/ip-" + std::string(tag) + "-XXXXXX";
    char* created = ::mkdtemp(tmpl.data());
    if (created == nullptr) {
      throw std::runtime_error("mkdtemp failed");
    }
    path_ = created;
  }

  ~ShortTempDir() {
    if (!path_.empty()) {
      std::filesystem::remove_all(path_);
    }
  }

  ShortTempDir(const ShortTempDir&) = delete;
  ShortTempDir& operator=(const ShortTempDir&) = delete;
  ShortTempDir(ShortTempDir&&) = delete;
  ShortTempDir& operator=(ShortTempDir&&) = delete;

  const std::filesystem::path& path() const noexcept { return path_; }

 private:
  std::filesystem::path path_;
};

class Gate {
 public:
  void open() {
    {
      const std::scoped_lock lock(mutex_);
      opened_ = true;
    }
    cv_.notify_all();
  }

  bool wait(std::string_view what, std::chrono::nanoseconds timeout = kWaitTimeout) {
    std::unique_lock lock(mutex_);
    const bool ok = cv_.wait_for(lock, timeout, [this] { return opened_; });
    EXPECT_TRUE(ok) << "timed out waiting for " << what;
    return ok;
  }

 private:
  std::mutex mutex_;
  std::condition_variable cv_;
  bool opened_ = false;
};

class WaitCounter {
 public:
  void bump() {
    {
      const std::scoped_lock lock(mutex_);
      ++count_;
    }
    cv_.notify_all();
  }

  bool wait_for(std::size_t target, std::string_view what,
                std::chrono::nanoseconds timeout = kWaitTimeout) {
    std::unique_lock lock(mutex_);
    const bool ok = cv_.wait_for(lock, timeout, [this, target] { return count_ >= target; });
    EXPECT_TRUE(ok) << "timed out waiting for " << what << " (count=" << count_
                    << ", target=" << target << ")";
    return ok;
  }

 private:
  mutable std::mutex mutex_;
  std::condition_variable cv_;
  std::size_t count_ = 0;
};

class FakeSink final : public BatchSink {
 public:
  using Handler = std::function<Result<void>(DeltaBatch&, const std::stop_token&)>;

  explicit FakeSink(Handler handler = {}) : handler_(std::move(handler)) {}

  Result<void> flush_batch(DeltaBatch& batch, std::stop_token stop) override {
    ++calls_;
    if (handler_) {
      return handler_(batch, stop);
    }
    std::uint64_t batch_delta = 0;
    for (const auto& [id, entry] : batch) {
      (void)id;
      batch_delta += static_cast<std::uint64_t>(entry.count);
    }
    flushed_delta_ += batch_delta;
    batch.clear();
    return {};
  }

  std::size_t calls() const noexcept { return calls_.load(); }

  std::uint64_t flushed_delta() const noexcept { return flushed_delta_.load(); }

 private:
  Handler handler_;
  std::atomic<std::size_t> calls_{0};
  std::atomic<std::uint64_t> flushed_delta_{0};
};

inline std::uint64_t total_flushed(const std::vector<FakeSink*>& sinks) {
  std::uint64_t sum = 0;
  for (const FakeSink* sink : sinks) {
    sum += sink->flushed_delta();
  }
  return sum;
}

inline void assert_pipeline_conservation(const MetricsSnapshot& snap, std::uint64_t flushed) {
  const std::uint64_t valid = snap.get(Metric::kValidEvents);
  const std::uint64_t accounted =
      flushed + snap.get(Metric::kUnresolvedDelta) + snap.get(Metric::kDeltaOverflowDrop) +
      snap.get(Metric::kActiveLimitDrop) + snap.get(Metric::kDroppedDeltaHandoff) +
      snap.get(Metric::kShutdownDroppedDelta);
  EXPECT_EQ(valid, accounted);
  EXPECT_EQ(snap.get_gauge(Metric::kActiveKeys), 0);
  EXPECT_EQ(snap.get_gauge(Metric::kActiveIdentityBytes), 0);
  EXPECT_EQ(snap.get_gauge(Metric::kParkedWorkers), 0);
}

inline void assert_socket_conservation(const MetricsSnapshot& snap, std::uint64_t flushed) {
  const std::uint64_t received = snap.get(Metric::kReceivedPackets);
  const std::uint64_t invalid = snap.get(Metric::kInvalidTruncatedPackets);
  const std::uint64_t valid = snap.get(Metric::kValidEvents);
  const std::uint64_t qdrop = snap.get(Metric::kWorkerQueueDrop);
  EXPECT_EQ(received, invalid + valid + qdrop);
  assert_pipeline_conservation(snap, flushed);
}

inline Config make_config(const ShortTempDir& tmp, int workers = 1) {
  Config cfg;
  cfg.socket_path = (tmp.path() / "access.sock").string();
  cfg.lock_path = (tmp.path() / "ingress.lock").string();
  cfg.ingress_id = 42;
  cfg.worker_shard_cnt = workers;
  cfg.flush_interval_ms = 60'000;
  return cfg;
}

inline void send_raw_packet(const std::string& socket_path, const std::vector<std::byte>& packet) {
  const int fd = ::socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  ASSERT_GE(fd, 0);

  struct sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  ASSERT_LT(socket_path.size(), sizeof(addr.sun_path));
  std::memcpy(addr.sun_path, socket_path.data(), socket_path.size() + 1);
  const auto addr_len =
      static_cast<socklen_t>(offsetof(struct sockaddr_un, sun_path) + socket_path.size() + 1);

  const ssize_t sent = ::sendto(fd, packet.data(), packet.size(), 0,
                                reinterpret_cast<const struct sockaddr*>(&addr), addr_len);
  ::close(fd);
  ASSERT_EQ(sent, static_cast<ssize_t>(packet.size()));
}

inline AccessEvent make_event(std::string object_name, std::string bucket_instance = "b-inst",
                              std::string bucket_name = "b-name") {
  return AccessEvent{
      .bucket = BucketId{.tenant = "", .instance = std::move(bucket_instance)},
      .bucket_name = std::move(bucket_name),
      .object_name = std::move(object_name),
      .kind = 'u',
      .instance = "",
  };
}

}  // namespace tiering::ingress::test
