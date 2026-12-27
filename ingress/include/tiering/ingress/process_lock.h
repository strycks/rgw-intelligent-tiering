// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <filesystem>

#include "tiering/error.h"

namespace tiering::ingress {

// Exclusive non-blocking flock guard preventing multiple ingress instances from sharing one lock.
class ProcessLock {
 public:
  ProcessLock() = default;
  ~ProcessLock();

  ProcessLock(const ProcessLock&) = delete;
  ProcessLock& operator=(const ProcessLock&) = delete;
  ProcessLock(ProcessLock&& other) noexcept;
  ProcessLock& operator=(ProcessLock&& other) noexcept;

  static Result<ProcessLock> acquire(const std::filesystem::path& lock_path);

  bool held() const noexcept { return fd_ >= 0; }

  void release() noexcept;

 private:
  explicit ProcessLock(int fd) noexcept : fd_(fd) {}

  int fd_ = -1;
};

}  // namespace tiering::ingress
