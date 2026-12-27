// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <cstddef>
#include <filesystem>
#include <span>

#include "tiering/error.h"

namespace tiering::ingress {

// Removes a leftover file at `socket_path` only if lstat confirms it is a Unix domain socket.
Result<void> cleanup_stale_socket(const std::filesystem::path& socket_path);

struct RecvResult {
  enum class Status {
    kPacket,
    kEmpty,
    kTruncated,
    kError,
  };

  Status status = Status::kEmpty;
  std::size_t size = 0;
  int err = 0;
};

// Move-only RAII wrapper for a non-blocking AF_UNIX SOCK_DGRAM listener socket.
class DatagramSocket {
 public:
  DatagramSocket() = default;
  ~DatagramSocket();

  DatagramSocket(const DatagramSocket&) = delete;
  DatagramSocket& operator=(const DatagramSocket&) = delete;
  DatagramSocket(DatagramSocket&& other) noexcept;
  DatagramSocket& operator=(DatagramSocket&& other) noexcept;

  static Result<DatagramSocket> bind(const std::filesystem::path& socket_path);

  int fd() const noexcept { return fd_; }

  const std::filesystem::path& path() const noexcept { return path_; }

  RecvResult receive(std::span<std::byte> buffer) noexcept;

  // Unlinks the socket path without closing the file descriptor, safe while another thread polls.
  void unlink_path() noexcept;
  void close() noexcept;

 private:
  DatagramSocket(int fd, std::filesystem::path path) noexcept
      : fd_(fd), path_(std::move(path)), owns_path_(true) {}

  int fd_ = -1;
  std::filesystem::path path_;
  bool owns_path_ = false;
};

// Move-only RAII wrapper for a non-blocking Linux eventfd used to wake poll().
class EventFd {
 public:
  EventFd() = default;
  ~EventFd();

  EventFd(const EventFd&) = delete;
  EventFd& operator=(const EventFd&) = delete;
  EventFd(EventFd&& other) noexcept;
  EventFd& operator=(EventFd&& other) noexcept;

  static Result<EventFd> create();

  int fd() const noexcept { return fd_; }

  // Retries EINTR and treats EAGAIN as already signalled. Returns false on unexpected errors.
  bool signal() noexcept;
  void drain() noexcept;
  void close() noexcept;

 private:
  explicit EventFd(int fd) noexcept : fd_(fd) {}

  int fd_ = -1;
};

}  // namespace tiering::ingress
