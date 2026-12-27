// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/file_io.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <filesystem>
#include <format>
#include <string>

#include "tiering/error.h"

namespace tiering {
namespace {

constexpr std::size_t kReadChunkBytes = std::size_t{64} * 1024U;

class ScopedFd {
 public:
  explicit ScopedFd(int fd) noexcept : fd_(fd) {}

  ScopedFd(const ScopedFd&) = delete;
  ScopedFd& operator=(const ScopedFd&) = delete;
  ScopedFd(ScopedFd&&) = delete;
  ScopedFd& operator=(ScopedFd&&) = delete;

  ~ScopedFd() {
    if (fd_ >= 0) {
      ::close(fd_);
    }
  }

  int get() const noexcept { return fd_; }

 private:
  int fd_ = -1;
};

}  // namespace

Result<std::string> read_file(const std::filesystem::path& path) {
  // open() stops at a zero byte and would read a different file than the one named.
  if (path.native().find('\0') != std::string::npos) {
    return fail(ErrorKind::kInvalid, "read file: name contains a zero byte", EINVAL);
  }
  const int raw_fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (raw_fd < 0) {
    const int err = errno;
    const ErrorKind kind =
        (err == ENOENT || err == ENOTDIR) ? ErrorKind::kNotFound : ErrorKind::kPermanent;
    return fail(kind, std::format("read file \"{}\": open failed", path.string()), err);
  }
  const ScopedFd fd(raw_fd);

  struct stat st{};
  if (::fstat(fd.get(), &st) != 0) {
    const int err = errno;
    return fail(ErrorKind::kPermanent, std::format("read file \"{}\": stat failed", path.string()),
                err);
  }
  if (S_ISDIR(st.st_mode)) {
    return fail(ErrorKind::kPermanent,
                std::format("read file \"{}\": is a directory", path.string()), EISDIR);
  }

  std::string content;
  std::array<char, kReadChunkBytes> buf{};
  for (;;) {
    const ssize_t n = ::read(fd.get(), buf.data(), buf.size());
    if (n > 0) {
      content.append(buf.data(), static_cast<std::size_t>(n));
      continue;
    }
    if (n == 0) {
      return content;
    }
    if (errno == EINTR) {
      continue;
    }
    const int err = errno;
    return fail(ErrorKind::kPermanent, std::format("read file \"{}\": read failed", path.string()),
                err);
  }
}

}  // namespace tiering
