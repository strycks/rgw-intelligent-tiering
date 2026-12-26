// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/ingress/process_lock.h"

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <filesystem>
#include <format>
#include <utility>

#include "tiering/error.h"

namespace tiering::ingress {

ProcessLock::~ProcessLock() { release(); }

ProcessLock::ProcessLock(ProcessLock&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}

ProcessLock& ProcessLock::operator=(ProcessLock&& other) noexcept {
  if (this != &other) {
    release();
    fd_ = std::exchange(other.fd_, -1);
  }
  return *this;
}

Result<ProcessLock> ProcessLock::acquire(const std::filesystem::path& lock_path) {
  if (lock_path.empty()) {
    return fail(ErrorKind::kInvalid, "lock_path must not be empty");
  }

  const std::string path_str = lock_path.string();
  const int fd = ::open(path_str.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
  if (fd < 0) {
    const int err = errno;
    return fail(ErrorKind::kPermanent,
                std::format("open lock file {}: {}", path_str, std::strerror(err)), err);
  }

  if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
    const int err = errno;
    ::close(fd);
    const ErrorKind kind =
        (err == EWOULDBLOCK || err == EAGAIN) ? ErrorKind::kConflict : ErrorKind::kPermanent;
    return fail(kind,
                std::format("acquire exclusive flock on {}: {} (another ingress instance is "
                            "running)",
                            path_str, std::strerror(err)),
                err);
  }

  return ProcessLock(fd);
}

void ProcessLock::release() noexcept {
  if (fd_ < 0) {
    return;
  }
  const int fd = std::exchange(fd_, -1);
  (void)::flock(fd, LOCK_UN);
  (void)::close(fd);
}

}  // namespace tiering::ingress
