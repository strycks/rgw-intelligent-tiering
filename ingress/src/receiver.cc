// SPDX-License-Identifier: LGPL-2.1-or-later
#include <sys/poll.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <mutex>
#include <span>
#include <stop_token>
#include <string>
#include <utility>
#include <vector>

#include "pipeline_internal.h"
#include "tiering/access_event.h"
#include "tiering/identity.h"
#include "tiering/ingress/metrics.h"
#include "tiering/ingress/pipeline.h"
#include "tiering/ingress/socket.h"
#include "tiering/rados_names.h"
#include "tiering/storage_key.h"

namespace tiering::ingress {
namespace {

constexpr int kRecvErrorBackoffMs = 100;

void wait_on_wake_fd(EventFd& wake_fd, const std::stop_token& stop) {
  struct pollfd pfd{.fd = wake_fd.fd(), .events = POLLIN, .revents = 0};
  const int rc = ::poll(&pfd, 1, kRecvErrorBackoffMs);
  if (rc > 0 && ((pfd.revents & POLLIN) != 0 || stop.stop_requested())) {
    wake_fd.drain();
  }
}

}  // namespace

bool Manager::dispatch_event(const AccessEvent& event) {
  auto storage_key = build_storage_key(event.object_name, event.kind, event.instance);
  if (!storage_key) {
    metrics_.inc(Metric::kInvalidTruncatedPackets);
    return false;
  }

  const std::string w_input =
      worker_input(event.bucket.tenant, event.bucket.instance, *storage_key);
  const std::uint32_t w_hash = djb32(w_input);
  const std::uint32_t o_hash = djb32(*storage_key);
  const int w_id = worker_id(w_hash, config_.worker_shard_cnt);

  QueuedEvent queued{
      .id = ObjectId{.bucket = event.bucket, .storage_key = *std::move(storage_key)},
      .bucket_name = event.bucket_name,
      .worker_hash = w_hash,
      .object_hash = o_hash,
  };

  if (workers_[static_cast<std::size_t>(w_id)]->events.try_push(std::move(queued))) {
    metrics_.inc(Metric::kValidEvents);
    return true;
  }

  metrics_.inc(Metric::kWorkerQueueDrop);
  return false;
}

void Manager::run_receiver_loop(const std::stop_token& stop) {
  const detail::ScopeExit mark_done([this] {
    {
      const std::scoped_lock lock(receiver_done_mutex_);
      receiver_done_ = true;
    }
    receiver_done_cv_.notify_all();
  });

  std::vector<std::byte> buffer(detail::kRecvBufferSize);
  std::array<struct pollfd, 2> fds{};
  fds[0] = {.fd = socket_.fd(), .events = POLLIN, .revents = 0};
  fds[1] = {.fd = wake_fd_.fd(), .events = POLLIN, .revents = 0};
  bool logged_recv_error = false;

  auto notify_packet = [this] {
    if (hooks_.on_packet_processed) {
      hooks_.on_packet_processed();
    }
  };

  while (!stop.stop_requested()) {
    fds[0].revents = 0;
    fds[1].revents = 0;

    const int rc = ::poll(fds.data(), fds.size(), -1);
    if (rc < 0) {
      const int err = errno;
      if (err == EINTR) {
        continue;
      }
      metrics_.set_gauge(Metric::kReadyState, 0);
      log_message(std::format("receiver poll failed: {}; stopping receiver", std::strerror(err)));
      return;
    }

    if (stop.stop_requested() || (fds[1].revents & POLLIN) != 0) {
      wake_fd_.drain();
      if (stop.stop_requested()) {
        return;
      }
    }

    if ((fds[0].revents & POLLNVAL) != 0 || (fds[1].revents & POLLNVAL) != 0) {
      metrics_.set_gauge(Metric::kReadyState, 0);
      log_message("receiver poll reported invalid descriptor; stopping receiver");
      return;
    }

    if ((fds[0].revents & (POLLERR | POLLHUP)) != 0 && (fds[0].revents & POLLIN) == 0) {
      if (!logged_recv_error) {
        log_message("receiver socket poll error; backing off before retry");
        logged_recv_error = true;
      }
      wait_on_wake_fd(wake_fd_, stop);
      continue;
    }

    if ((fds[0].revents & POLLIN) == 0) {
      continue;
    }

    bool saw_recv_error = false;
    while (!stop.stop_requested()) {
      const RecvResult recv = socket_.receive(buffer);
      if (recv.status == RecvResult::Status::kEmpty) {
        break;
      }
      if (recv.status == RecvResult::Status::kError) {
        if (!logged_recv_error) {
          log_message(std::format("receiver recvmsg failed: {}; backing off before retry",
                                  std::strerror(recv.err)));
          logged_recv_error = true;
        }
        saw_recv_error = true;
        break;
      }

      metrics_.inc(Metric::kReceivedPackets);

      if (recv.status == RecvResult::Status::kTruncated) {
        metrics_.inc(Metric::kInvalidTruncatedPackets);
        notify_packet();
        continue;
      }

      const auto decoded =
          decode_access_event(std::span<const std::byte>(buffer.data(), recv.size),
                              static_cast<std::size_t>(config_.max_identity_bytes));
      if (!decoded) {
        metrics_.inc(Metric::kInvalidTruncatedPackets);
        notify_packet();
        continue;
      }

      (void)dispatch_event(*decoded);
      notify_packet();
    }

    if (saw_recv_error && !stop.stop_requested()) {
      wait_on_wake_fd(wake_fd_, stop);
    }
  }
}

}  // namespace tiering::ingress
