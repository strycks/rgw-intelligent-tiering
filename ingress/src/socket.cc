// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/ingress/socket.h"

#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <filesystem>
#include <format>
#include <span>
#include <string>
#include <utility>

#include "tiering/error.h"
#include "tiering/ingress/config.h"

namespace tiering::ingress {

Result<void> cleanup_stale_socket(const std::filesystem::path& socket_path) {
  const std::string path_str = socket_path.string();
  struct stat st{};
  if (::lstat(path_str.c_str(), &st) != 0) {
    const int err = errno;
    if (err == ENOENT) {
      return {};
    }
    return fail(ErrorKind::kPermanent,
                std::format("lstat socket_path {}: {}", path_str, std::strerror(err)), err);
  }

  if (!S_ISSOCK(st.st_mode)) {
    return fail(ErrorKind::kInvalid,
                std::format("configured socket_path {} exists but is not a unix socket "
                            "(mode: {:o}); refusing to unlink",
                            path_str, st.st_mode));
  }

  const std::filesystem::path dir = socket_path.parent_path();
  if (dir.empty() || dir == "/" || dir == ".") {
    return fail(ErrorKind::kInvalid,
                std::format("unsafe parent directory for socket_path: {}", dir.string()));
  }

  if (::unlink(path_str.c_str()) != 0) {
    const int err = errno;
    return fail(ErrorKind::kPermanent,
                std::format("remove stale socket {}: {}", path_str, std::strerror(err)), err);
  }

  return {};
}

DatagramSocket::~DatagramSocket() { close(); }

DatagramSocket::DatagramSocket(DatagramSocket&& other) noexcept
    : fd_(std::exchange(other.fd_, -1)),
      path_(std::move(other.path_)),
      owns_path_(std::exchange(other.owns_path_, false)) {}

DatagramSocket& DatagramSocket::operator=(DatagramSocket&& other) noexcept {
  if (this != &other) {
    close();
    fd_ = std::exchange(other.fd_, -1);
    path_ = std::move(other.path_);
    owns_path_ = std::exchange(other.owns_path_, false);
  }
  return *this;
}

Result<DatagramSocket> DatagramSocket::bind(const std::filesystem::path& socket_path) {
  const std::string path_str = socket_path.string();
  if (path_str.empty() || path_str.front() != '/') {
    return fail(ErrorKind::kInvalid, "socket_path must be an absolute path");
  }
  if (path_str.size() >= kMaxUnixSocketPathLength) {
    return fail(ErrorKind::kInvalid, "socket_path exceeds Linux AF_UNIX limit (108 bytes)");
  }

  if (const auto cleaned = cleanup_stale_socket(socket_path); !cleaned) {
    return std::unexpected(cleaned.error());
  }

  const int fd = ::socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  if (fd < 0) {
    const int err = errno;
    return fail(ErrorKind::kPermanent,
                std::format("create unixgram socket: {}", std::strerror(err)), err);
  }

  struct sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  static_assert(sizeof(addr.sun_path) == kMaxUnixSocketPathLength);
  std::memcpy(addr.sun_path, path_str.data(), path_str.size() + 1);
  const auto addr_len =
      static_cast<socklen_t>(offsetof(struct sockaddr_un, sun_path) + path_str.size() + 1);

  if (::bind(fd, reinterpret_cast<const struct sockaddr*>(&addr), addr_len) != 0) {
    const int err = errno;
    ::close(fd);
    return fail(ErrorKind::kPermanent,
                std::format("bind unixgram on {}: {}", path_str, std::strerror(err)), err);
  }

  if (::chmod(path_str.c_str(), 0666) != 0) {
    const int err = errno;
    ::unlink(path_str.c_str());
    ::close(fd);
    return fail(ErrorKind::kPermanent,
                std::format("chmod unixgram socket {}: {}", path_str, std::strerror(err)), err);
  }

  return DatagramSocket(fd, socket_path);
}

RecvResult DatagramSocket::receive(std::span<std::byte> buffer) noexcept {
  struct iovec iov{};
  iov.iov_base = buffer.data();
  iov.iov_len = buffer.size();

  // Omit msg_control so the kernel never installs SCM_RIGHTS descriptors into this process.
  struct msghdr msg{};
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;

  const ssize_t n = ::recvmsg(fd_, &msg, 0);
  if (n < 0) {
    const int err = errno;
    if (err == EAGAIN || err == EWOULDBLOCK || err == EINTR) {
      return {.status = RecvResult::Status::kEmpty};
    }
    return {.status = RecvResult::Status::kError, .err = err};
  }

  const bool truncated = (msg.msg_flags & MSG_TRUNC) != 0;
  const bool ctruncated = (msg.msg_flags & MSG_CTRUNC) != 0;
  if (truncated || ctruncated) {
    return {.status = RecvResult::Status::kTruncated, .size = static_cast<std::size_t>(n)};
  }

  return {.status = RecvResult::Status::kPacket, .size = static_cast<std::size_t>(n)};
}

void DatagramSocket::unlink_path() noexcept {
  if (!owns_path_) {
    return;
  }
  owns_path_ = false;
  (void)::unlink(path_.c_str());
}

void DatagramSocket::close() noexcept {
  unlink_path();
  if (fd_ >= 0) {
    const int fd = std::exchange(fd_, -1);
    (void)::close(fd);
  }
}

EventFd::~EventFd() { close(); }

EventFd::EventFd(EventFd&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}

EventFd& EventFd::operator=(EventFd&& other) noexcept {
  if (this != &other) {
    close();
    fd_ = std::exchange(other.fd_, -1);
  }
  return *this;
}

Result<EventFd> EventFd::create() {
  const int fd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  if (fd < 0) {
    const int err = errno;
    return fail(ErrorKind::kPermanent, std::format("create eventfd: {}", std::strerror(err)), err);
  }
  return EventFd(fd);
}

bool EventFd::signal() noexcept {
  if (fd_ < 0) {
    return false;
  }
  const std::uint64_t value = 1;
  for (;;) {
    const ssize_t rc = ::write(fd_, &value, sizeof(value));
    if (rc == static_cast<ssize_t>(sizeof(value))) {
      return true;
    }
    if (rc < 0 && errno == EINTR) {
      continue;
    }
    if (rc < 0 && errno == EAGAIN) {
      return true;
    }
    return false;
  }
}

void EventFd::drain() noexcept {
  if (fd_ < 0) {
    return;
  }
  std::uint64_t value = 0;
  while (::read(fd_, &value, sizeof(value)) == static_cast<ssize_t>(sizeof(value))) {
  }
}

void EventFd::close() noexcept {
  if (fd_ >= 0) {
    const int fd = std::exchange(fd_, -1);
    (void)::close(fd);
  }
}

}  // namespace tiering::ingress
