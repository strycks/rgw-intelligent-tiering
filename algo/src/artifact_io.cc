// SPDX-License-Identifier: LGPL-2.1-or-later
#include <fcntl.h>
#include <stdlib.h>  // NOLINT(modernize-deprecated-headers): mkstemp is POSIX.
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <format>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "artifact_codec.h"
#include "tiering/algo/artifact.h"
#include "tiering/error.h"

namespace tiering::algo {
namespace artifact_detail {
namespace {

class TempFileGuard {
 public:
  TempFileGuard(int fd, std::filesystem::path path) noexcept : fd_(fd), path_(std::move(path)) {}

  TempFileGuard(const TempFileGuard&) = delete;
  TempFileGuard& operator=(const TempFileGuard&) = delete;
  TempFileGuard(TempFileGuard&&) = delete;
  TempFileGuard& operator=(TempFileGuard&&) = delete;

  ~TempFileGuard() {
    if (fd_ >= 0) {
      ::close(fd_);
    }
    if (!path_.empty()) {
      ::unlink(path_.c_str());
    }
  }

  int fd() const noexcept { return fd_; }

  const std::filesystem::path& path() const noexcept { return path_; }

  void mark_closed() noexcept { fd_ = -1; }

  void release() noexcept { path_.clear(); }

 private:
  int fd_ = -1;
  std::filesystem::path path_;
};

Result<void> write_all(int fd, std::string_view data, ssize_t (*write_fn)(int, const void*, size_t),
                       const std::filesystem::path& target) {
  std::size_t offset = 0;
  while (offset < data.size()) {
    const ssize_t n = write_fn(fd, data.data() + offset, data.size() - offset);
    if (n > 0) {
      offset += static_cast<std::size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR) {
      continue;
    }
    const int err = n < 0 ? errno : EIO;
    return fail(ErrorKind::kPermanent,
                std::format("write temp file for \"{}\": write failed", target.string()), err);
  }
  return {};
}

}  // namespace

// Matches Go's strconv.FormatFloat(value, 'g', -1, 64) (go1.26.6): scientific notation when
// exp < -4 or exp >= 6, at least two exponent digits with sign, and no trailing zeros.
std::string go_format_float_g(double value) {
  if (std::isnan(value)) {
    return "NaN";
  }
  if (std::isinf(value)) {
    return value < 0.0 ? "-Inf" : "+Inf";
  }
  std::string out;
  if (std::signbit(value)) {
    out.push_back('-');
    value = -value;
  }
  if (value == 0.0) {
    out.push_back('0');
    return out;
  }

  std::array<char, 64> buf{};
  const auto res =
      std::to_chars(buf.data(), buf.data() + buf.size(), value, std::chars_format::scientific);
  const std::string_view sci(buf.data(), static_cast<std::size_t>(res.ptr - buf.data()));
  const std::size_t e_pos = sci.find('e');
  int exp = 0;
  std::from_chars(sci.data() + e_pos + 1 + (sci[e_pos + 1] == '+' ? 1 : 0), sci.data() + sci.size(),
                  exp);

  std::array<char, 32> digits{};
  std::size_t ndigits = 0;
  for (std::size_t i = 0; i < e_pos; ++i) {
    if (sci[i] != '.') {
      digits[ndigits++] = sci[i];
    }
  }

  if (exp < -4 || exp >= 6) {
    out.push_back(digits[0]);
    if (ndigits > 1) {
      out.push_back('.');
      out.append(digits.data() + 1, ndigits - 1);
    }
    out.push_back('e');
    out.push_back(exp < 0 ? '-' : '+');
    const int abs_exp = exp < 0 ? -exp : exp;
    if (abs_exp < 10) {
      out.push_back('0');
    }
    std::array<char, 16> exp_buf{};
    const auto exp_res = std::to_chars(exp_buf.data(), exp_buf.data() + exp_buf.size(), abs_exp);
    out.append(exp_buf.data(), static_cast<std::size_t>(exp_res.ptr - exp_buf.data()));
    return out;
  }

  if (exp < 0) {
    out.append("0.");
    out.append(static_cast<std::size_t>(-exp - 1), '0');
    out.append(digits.data(), ndigits);
  } else {
    const auto int_digits = static_cast<std::size_t>(exp) + 1U;
    if (int_digits >= ndigits) {
      out.append(digits.data(), ndigits);
      out.append(int_digits - ndigits, '0');
    } else {
      out.append(digits.data(), int_digits);
      out.push_back('.');
      out.append(digits.data() + int_digits, ndigits - int_digits);
    }
  }
  return out;
}

int create_temp_file(const std::filesystem::path& dir, const std::filesystem::path& base,
                     mode_t mode, std::string& tmpl_out) {
  if (mode == 0600) {
    tmpl_out = (dir / (base.string() + ".tmp.XXXXXX")).string();
    return ::mkstemp(tmpl_out.data());
  }
  // Use O_CREAT|O_EXCL so the kernel applies the process umask without touching global state.
  std::random_device rd;
  for (int attempt = 0; attempt < 128; ++attempt) {
    const std::uint64_t r = (static_cast<std::uint64_t>(rd()) << 32U) ^ rd();
    tmpl_out = (dir / std::format("{}.tmp.{:016x}", base.string(), r)).string();
    const int fd = ::open(tmpl_out.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode);
    if (fd >= 0 || errno != EEXIST) {
      return fd;
    }
  }
  errno = EEXIST;
  return -1;
}

Result<void> mkdir_all(const std::filesystem::path& path) {
  if (path.native().find('\0') != std::string::npos) {
    return fail(ErrorKind::kInvalid, "mkdir: name contains a zero byte", EINVAL);
  }
  if (path.empty()) {
    return {};
  }
  // Create each missing component with 0755 so the kernel applies umask, matching Go's MkdirAll.
  std::filesystem::path cur;
  for (const auto& part : path) {
    cur /= part;
    if (part.empty() || part == "/") {
      continue;
    }
    if (::mkdir(cur.c_str(), 0755) == 0) {
      continue;
    }
    const int err = errno;
    if (err == EEXIST) {
      struct stat st{};
      if (::stat(cur.c_str(), &st) != 0) {
        const int st_err = errno;
        return fail(
            ErrorKind::kPermanent,
            std::format("mkdir {}: {}", cur.string(), std::generic_category().message(st_err)),
            st_err);
      }
      if (S_ISDIR(st.st_mode)) {
        continue;
      }
      return fail(
          ErrorKind::kPermanent,
          std::format("mkdir {}: {}", cur.string(), std::generic_category().message(ENOTDIR)),
          ENOTDIR);
    }
    return fail(ErrorKind::kPermanent,
                std::format("mkdir {}: {}", cur.string(), std::generic_category().message(err)),
                err);
  }
  return {};
}

Result<void> write_file_atomic(const std::filesystem::path& path, std::string_view data,
                               const AtomicWriteOps& ops, mode_t mode) {
  if (path.native().find('\0') != std::string::npos) {
    return fail(ErrorKind::kInvalid, "write file: name contains a zero byte", EINVAL);
  }
  const std::filesystem::path base = path.filename();
  if (base.empty() || base == "." || base == "..") {
    return fail(ErrorKind::kInvalid,
                std::format("write file \"{}\": target is not a file path", path.string()), EINVAL);
  }
  std::filesystem::path dir = path.parent_path();
  if (dir.empty()) {
    dir = ".";
  }

  if (auto ok = mkdir_all(dir); !ok) {
    return fail(ok.error().kind,
                std::format("mkdir for \"{}\": {}", path.string(), ok.error().message),
                ok.error().code);
  }

  std::string tmpl;
  const int raw_fd = create_temp_file(dir, base, mode, tmpl);
  if (raw_fd < 0) {
    const int err = errno;
    return fail(ErrorKind::kPermanent,
                std::format("create temp file for \"{}\": mkstemp failed", path.string()), err);
  }
  TempFileGuard guard(raw_fd, tmpl);

  const auto write_fn = ops.write_fn != nullptr ? ops.write_fn : &::write;
  const auto close_fn = ops.close_fn != nullptr ? ops.close_fn : &::close;
  const auto rename_fn = ops.rename_fn != nullptr ? ops.rename_fn : &::rename;

  if (auto ok = write_all(guard.fd(), data, write_fn, path); !ok) {
    return ok;
  }
  const int fd = guard.fd();
  guard.mark_closed();
  if (close_fn(fd) != 0) {
    const int err = errno;
    // Close the real descriptor if an injected close hook simulated failure without closing it.
    if (ops.close_fn != nullptr) {
      ::close(fd);
    }
    return fail(ErrorKind::kPermanent,
                std::format("close temp file for \"{}\": close failed", path.string()), err);
  }
  if (rename_fn(guard.path().c_str(), path.c_str()) != 0) {
    const int err = errno;
    return fail(
        ErrorKind::kPermanent,
        std::format("rename \"{}\" to \"{}\": rename failed", guard.path().string(), path.string()),
        err);
  }
  guard.release();
  return {};
}

}  // namespace artifact_detail

std::string format_candidate_id(double alpha, std::span<const double> theta,
                                std::int64_t min_object_size_bytes) {
  std::string out = "a=";
  out.append(artifact_detail::go_format_float_g(alpha));
  out.append(";t=");
  for (std::size_t i = 0; i < theta.size(); ++i) {
    if (i > 0) {
      out.push_back(',');
    }
    out.append(artifact_detail::go_format_float_g(theta[i]));
  }
  out.append(";m=");
  out.append(std::to_string(min_object_size_bytes));
  return out;
}

}  // namespace tiering::algo
