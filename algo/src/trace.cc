// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/algo/trace.h"

#include <fcntl.h>
#include <openssl/evp.h>
#include <openssl/types.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <zconf.h>
#include <zlib.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tiering/error.h"
#include "tiering/file_io.h"
#include "tiering/strict_json.h"

namespace tiering::algo {
namespace {

constexpr std::string_view kHexDigits = "0123456789abcdef";
constexpr std::size_t kIoChunkBytes = std::size_t{64} * 1024U;
constexpr std::int64_t kMaxInitialRowReserve = 1024;
constexpr std::uint64_t kMaxUint32 = std::numeric_limits<std::uint32_t>::max();

bool is_lower_hex_64(std::string_view s) noexcept {
  if (s.size() != 64) {
    return false;
  }
  for (const char ch : s) {
    const bool ok = (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
    if (!ok) {
      return false;
    }
  }
  return true;
}

bool is_blank(std::string_view s) noexcept {
  for (const char ch : s) {
    if (std::isspace(static_cast<unsigned char>(ch)) == 0) {
      return false;
    }
  }
  return true;
}

std::string to_hex(const unsigned char* data, unsigned int len) {
  std::string out;
  out.reserve(static_cast<std::size_t>(len) * 2);
  for (unsigned int i = 0; i < len; ++i) {
    out.push_back(kHexDigits[data[i] >> 4]);
    out.push_back(kHexDigits[data[i] & 0x0fU]);
  }
  return out;
}

std::size_t trimmed_crlf_len(std::string_view s) noexcept {
  std::size_t end = s.size();
  while (end > 0 && (s[end - 1] == '\n' || s[end - 1] == '\r')) {
    --end;
  }
  return end;
}

class ScopedFd {
 public:
  ScopedFd() = default;

  explicit ScopedFd(int fd) noexcept : fd_(fd) {}

  ScopedFd(const ScopedFd&) = delete;
  ScopedFd& operator=(const ScopedFd&) = delete;

  ScopedFd(ScopedFd&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}

  ScopedFd& operator=(ScopedFd&& other) noexcept {
    if (this != &other) {
      reset(std::exchange(other.fd_, -1));
    }
    return *this;
  }

  ~ScopedFd() { reset(-1); }

  int get() const noexcept { return fd_; }

  void reset(int fd) noexcept {
    if (fd_ >= 0) {
      ::close(fd_);
    }
    fd_ = fd;
  }

 private:
  int fd_ = -1;
};

// Reject embedded NUL bytes before calling ::open so POSIX never truncates the path.
Result<ScopedFd> open_readonly(const std::filesystem::path& path, std::string_view label) {
  if (path.native().find('\0') != std::string::npos) {
    return fail(ErrorKind::kInvalid, std::string(label) + ": name contains a zero byte", EINVAL);
  }
  const int raw_fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (raw_fd < 0) {
    const int err = errno;
    const ErrorKind kind =
        (err == ENOENT || err == ENOTDIR) ? ErrorKind::kNotFound : ErrorKind::kPermanent;
    return fail(kind, std::string(label) + " " + path.string() + ": failed", err);
  }
  ScopedFd fd(raw_fd);
  struct stat st{};
  if (::fstat(fd.get(), &st) != 0) {
    const int err = errno;
    return fail(ErrorKind::kPermanent, std::string(label) + " " + path.string() + ": stat failed",
                err);
  }
  if (S_ISDIR(st.st_mode)) {
    return fail(ErrorKind::kPermanent,
                std::string(label) + " " + path.string() + ": is a directory", EISDIR);
  }
  return fd;
}

ssize_t read_chunk(int fd, std::array<char, kIoChunkBytes>& buf) noexcept {
  for (;;) {
    const ssize_t n = ::read(fd, buf.data(), buf.size());
    if (n < 0 && errno == EINTR) {
      continue;
    }
    return n;
  }
}

class LineReader {
 public:
  LineReader() = default;
  LineReader(const LineReader&) = delete;
  LineReader& operator=(const LineReader&) = delete;
  LineReader(LineReader&&) = delete;
  LineReader& operator=(LineReader&&) = delete;

  ~LineReader() {
    if (inflate_init_) {
      inflateEnd(&zs_);
    }
  }

  Result<void> open(const std::filesystem::path& path, std::size_t max_line_bytes) {
    max_line_bytes_ = max_line_bytes;
    auto fd_res = open_readonly(path, "open trace");
    if (!fd_res) {
      return std::unexpected(fd_res.error());
    }
    fd_ = std::move(*fd_res);
    const std::string name = path.string();
    gzip_ = name.size() >= 3 && name.compare(name.size() - 3, 3, ".gz") == 0;
    if (gzip_) {
      zs_ = {};
      gz_hdr_ = {};
      const int rc = inflateInit2(&zs_, 16 + MAX_WBITS);
      if (rc != Z_OK) {
        return fail(ErrorKind::kInvalid, "open gzip trace " + name + ": inflateInit2 failed");
      }
      inflate_init_ = true;
      if (inflateGetHeader(&zs_, &gz_hdr_) != Z_OK) {
        return fail(ErrorKind::kInvalid, "open gzip trace " + name + ": inflateGetHeader failed");
      }

      // Validate completion of the first gzip header at open time (matching Go's
      // gzip.NewReader, which reports empty/non-gzip headers at line 0), while keeping
      // header-complete payload errors deferred to line 1+.
      while (gz_hdr_.done == 0 && !eof_ && !pending_error_.has_value()) {
        fill();
      }
      if (gz_hdr_.done != 1 && pending_error_.has_value()) {
        const Error err = *pending_error_;
        return fail(err.kind, "open gzip trace " + name + ": " + err.message, err.code);
      }
    }
    return {};
  }

  // Returns std::nullopt on clean EOF.
  Result<std::optional<std::string>> next_line() {
    for (;;) {
      const std::size_t nl = pending_.find('\n');
      if (nl != std::string::npos) {
        if (nl > max_line_bytes_ + 2U) {
          return fail(ErrorKind::kInvalid, "line exceeds maximum allowed length");
        }
        const std::size_t len = trimmed_crlf_len(std::string_view(pending_.data(), nl));
        if (len > max_line_bytes_) {
          return fail(ErrorKind::kInvalid, "line exceeds maximum allowed length");
        }
        std::string line = pending_.substr(0, len);
        pending_.erase(0, nl + 1);
        return std::optional<std::string>(std::move(line));
      }
      if (pending_.size() > max_line_bytes_ + 2U) {
        return fail(ErrorKind::kInvalid, "line exceeds maximum allowed length");
      }
      if (pending_error_.has_value()) {
        return std::unexpected(*pending_error_);
      }
      if (eof_) {
        if (pending_.empty()) {
          return std::optional<std::string>(std::nullopt);
        }
        const std::size_t unterm_len = trimmed_crlf_len(pending_);
        if (unterm_len > max_line_bytes_) {
          return fail(ErrorKind::kInvalid, "line exceeds maximum allowed length");
        }
        std::string line = pending_.substr(0, unterm_len);
        pending_.clear();
        return std::optional<std::string>(std::move(line));
      }
      fill();
    }
  }

 private:
  void append_bounded(const char* data, std::size_t n) {
    // Reject an oversized raw line (including trailing CRs) before appending.
    const std::string_view chunk(data, n);
    const std::size_t nl = chunk.find('\n');
    const std::size_t first_line_add = (nl == std::string_view::npos) ? n : nl;
    if (pending_.size() + first_line_add > max_line_bytes_ + 2U) {
      pending_error_ = Error{
          .kind = ErrorKind::kInvalid, .code = 0, .message = "line exceeds maximum allowed length"};
      return;
    }
    pending_.append(data, n);
  }

  void fill() {
    if (!gzip_) {
      const ssize_t n = read_chunk(fd_.get(), in_buf_);
      if (n > 0) {
        append_bounded(in_buf_.data(), static_cast<std::size_t>(n));
      } else if (n == 0) {
        eof_ = true;
      } else {
        pending_error_ =
            Error{.kind = ErrorKind::kTransient, .code = errno, .message = "read error"};
      }
      return;
    }

    if (zs_.avail_in == 0) {
      const ssize_t n = read_chunk(fd_.get(), in_buf_);
      if (n < 0) {
        pending_error_ =
            Error{.kind = ErrorKind::kTransient, .code = errno, .message = "read error"};
        return;
      }
      if (n == 0) {
        if (stream_ended_) {
          eof_ = true;
          return;
        }
        pending_error_ = Error{.kind = ErrorKind::kInvalid,
                               .code = 0,
                               .message = saw_input_ ? "truncated gzip stream" : "unexpected EOF"};
        return;
      }
      saw_input_ = true;
      zs_.next_in = reinterpret_cast<Bytef*>(in_buf_.data());
      zs_.avail_in = static_cast<uInt>(n);
    }

    if (stream_ended_) {
      const int rc = inflateReset(&zs_);
      if (rc != Z_OK) {
        pending_error_ =
            Error{.kind = ErrorKind::kInvalid, .code = 0, .message = "gzip inflateReset failed"};
        return;
      }
      stream_ended_ = false;
    }

    zs_.next_out = reinterpret_cast<Bytef*>(out_buf_.data());
    zs_.avail_out = static_cast<uInt>(out_buf_.size());
    const int rc = inflate(&zs_, Z_NO_FLUSH);
    const std::size_t produced = out_buf_.size() - zs_.avail_out;
    if (produced > 0) {
      append_bounded(out_buf_.data(), produced);
      if (pending_error_.has_value()) {
        return;
      }
    }
    if (rc != Z_OK && rc != Z_STREAM_END) {
      pending_error_ =
          Error{.kind = ErrorKind::kInvalid, .code = 0, .message = "gzip inflate failed"};
      return;
    }
    if (rc == Z_STREAM_END) {
      stream_ended_ = true;
      if (zs_.avail_in == 0) {
        const ssize_t next_n = read_chunk(fd_.get(), in_buf_);
        if (next_n < 0) {
          pending_error_ =
              Error{.kind = ErrorKind::kTransient, .code = errno, .message = "read error"};
          return;
        }
        if (next_n == 0) {
          eof_ = true;
        } else {
          saw_input_ = true;
          zs_.next_in = reinterpret_cast<Bytef*>(in_buf_.data());
          zs_.avail_in = static_cast<uInt>(next_n);
        }
      }
    }
  }

  ScopedFd fd_;
  bool gzip_ = false;
  bool inflate_init_ = false;
  bool saw_input_ = false;
  bool stream_ended_ = false;
  bool eof_ = false;
  z_stream zs_{};
  gz_header gz_hdr_{};
  std::array<char, kIoChunkBytes> in_buf_{};
  std::array<char, kIoChunkBytes> out_buf_{};
  std::string pending_;
  std::optional<Error> pending_error_;
  std::size_t max_line_bytes_ = 0;
};

std::string build_expected_header(std::int64_t n_days) {
  std::string header = "object_id,class";
  header.reserve(header.size() + static_cast<std::size_t>(n_days) * 8);
  for (std::int64_t d = 0; d < n_days; ++d) {
    header.append(",y_");
    header.append(std::to_string(d));
  }
  return header;
}

Result<std::uint32_t> parse_count(std::string_view col, std::int64_t line_num, std::int64_t day) {
  if (col.empty() || col.find_first_of("+-.") != std::string_view::npos) {
    return fail(ErrorKind::kInvalid, "line " + std::to_string(line_num) + ": invalid count \"" +
                                         std::string(col) + "\": must be unsigned integer");
  }
  if (col.size() > 1 && col[0] == '0') {
    return fail(ErrorKind::kInvalid, "line " + std::to_string(line_num) + ": invalid count \"" +
                                         std::string(col) + "\": leading zero not allowed");
  }
  std::uint64_t val = 0;
  for (const char ch : col) {
    if (ch < '0' || ch > '9') {
      return fail(ErrorKind::kInvalid, "line " + std::to_string(line_num) + ": invalid count \"" +
                                           std::string(col) + "\": must be unsigned integer");
    }
    const auto digit = static_cast<std::uint64_t>(ch - '0');
    if (val > (kMaxUint32 - digit) / 10ULL) {
      return fail(ErrorKind::kInvalid, "line " + std::to_string(line_num) + ": invalid count \"" +
                                           std::string(col) + "\": exceeds 4294967295");
    }
    val = val * 10ULL + digit;
  }
  if (day == 0 && val == 0) {
    return fail(ErrorKind::kInvalid,
                "line " + std::to_string(line_num) + ": y_0 must be >= 1, got 0");
  }
  return static_cast<std::uint32_t>(val);
}

std::size_t count_csv_cols(std::string_view line) noexcept {
  return 1U + static_cast<std::size_t>(std::count(line.begin(), line.end(), ','));
}

std::vector<std::string_view> split_csv(std::string_view line, std::size_t expected_cols) {
  std::vector<std::string_view> cols;
  cols.reserve(expected_cols);
  std::size_t start = 0;
  for (;;) {
    const std::size_t comma = line.find(',', start);
    if (comma == std::string_view::npos) {
      cols.push_back(line.substr(start));
      break;
    }
    cols.push_back(line.substr(start, comma - start));
    start = comma + 1;
  }
  return cols;
}

}  // namespace

bool validate_object_id(std::string_view id) noexcept {
  if (id.empty() || id.size() > 256) {
    return false;
  }
  for (const char ch : id) {
    const bool ok = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
                    (ch >= '0' && ch <= '9') || ch == '.' || ch == '_' || ch == ':' || ch == '/' ||
                    ch == '-';
    if (!ok) {
      return false;
    }
  }
  return true;
}

bool validate_label_class(std::string_view label_class) noexcept {
  if (label_class.empty() || label_class.size() > 32) {
    return false;
  }
  for (const char ch : label_class) {
    const bool ok = (ch >= 'a' && ch <= 'z') || ch == '_';
    if (!ok) {
      return false;
    }
  }
  return true;
}

Result<std::string> bytes_sha256(std::string_view data) {
  using CtxPtr = std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)>;
  CtxPtr ctx(EVP_MD_CTX_new(), &EVP_MD_CTX_free);
  if (!ctx) {
    return fail(ErrorKind::kPermanent, "EVP_MD_CTX_new failed");
  }
  if (EVP_DigestInit_ex(ctx.get(), EVP_sha256(), nullptr) != 1) {
    return fail(ErrorKind::kPermanent, "EVP_DigestInit_ex failed");
  }
  if (!data.empty() && EVP_DigestUpdate(ctx.get(), data.data(), data.size()) != 1) {
    return fail(ErrorKind::kPermanent, "EVP_DigestUpdate failed");
  }
  std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
  unsigned int digest_len = 0;
  if (EVP_DigestFinal_ex(ctx.get(), digest.data(), &digest_len) != 1) {
    return fail(ErrorKind::kPermanent, "EVP_DigestFinal_ex failed");
  }
  return to_hex(digest.data(), digest_len);
}

Result<std::string> file_sha256(const std::filesystem::path& path) {
  auto fd_res = open_readonly(path, "open");
  if (!fd_res) {
    return std::unexpected(fd_res.error());
  }
  const ScopedFd fd = std::move(*fd_res);
  using CtxPtr = std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)>;
  CtxPtr ctx(EVP_MD_CTX_new(), &EVP_MD_CTX_free);
  if (!ctx) {
    return fail(ErrorKind::kPermanent, "EVP_MD_CTX_new failed");
  }
  if (EVP_DigestInit_ex(ctx.get(), EVP_sha256(), nullptr) != 1) {
    return fail(ErrorKind::kPermanent, "EVP_DigestInit_ex failed");
  }
  std::array<char, kIoChunkBytes> buf{};
  for (;;) {
    const ssize_t n = read_chunk(fd.get(), buf);
    if (n > 0) {
      if (EVP_DigestUpdate(ctx.get(), buf.data(), static_cast<std::size_t>(n)) != 1) {
        return fail(ErrorKind::kPermanent, "EVP_DigestUpdate failed");
      }
      continue;
    }
    if (n == 0) {
      break;
    }
    return fail(ErrorKind::kTransient, "read " + path.string() + ": failed", errno);
  }
  std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
  unsigned int digest_len = 0;
  if (EVP_DigestFinal_ex(ctx.get(), digest.data(), &digest_len) != 1) {
    return fail(ErrorKind::kPermanent, "EVP_DigestFinal_ex failed");
  }
  return to_hex(digest.data(), digest_len);
}

Result<TraceMeta> load_trace_meta(const std::filesystem::path& path) {
  auto content_res = read_file(path);
  if (!content_res) {
    return fail(content_res.error().kind,
                "read meta " + path.string() + ": " + content_res.error().message,
                content_res.error().code);
  }
  const std::string& content = *content_res;

  auto parsed = parse_strict_json(content);
  if (!parsed) {
    return fail(ErrorKind::kInvalid, "parse meta " + path.string() + ": " + parsed.error().message);
  }

  TraceMeta meta;
  JsonFields fields(*parsed, "meta");
  fields.required("schema", meta.schema)
      .required("source", meta.source)
      .required("n_days", meta.n_days)
      .required("n_objects", meta.n_objects)
      .required("trace_sha256", meta.trace_sha256)
      .optional("generator_config_sha256", meta.generator_config_sha256)
      .optional("seed", meta.seed);
  if (auto ok = fields.finish(); !ok) {
    return fail(ErrorKind::kInvalid, "meta " + path.string() + ": " + ok.error().message);
  }

  if (meta.schema != kTraceSchemaV2) {
    return fail(ErrorKind::kInvalid, "meta " + path.string() + ": invalid schema \"" + meta.schema +
                                         "\", expected '" + std::string(kTraceSchemaV2) + "'");
  }
  if (is_blank(meta.source)) {
    return fail(ErrorKind::kInvalid, "meta " + path.string() + ": missing source");
  }
  if (meta.n_days < 1 || meta.n_days > kMaxTraceDays) {
    return fail(ErrorKind::kInvalid, "meta " + path.string() +
                                         ": n_days must be in [1, 100000], got " +
                                         std::to_string(meta.n_days));
  }
  if (meta.n_objects < 1) {
    return fail(ErrorKind::kInvalid, "meta " + path.string() + ": n_objects must be >= 1, got " +
                                         std::to_string(meta.n_objects));
  }
  if (!is_lower_hex_64(meta.trace_sha256)) {
    return fail(ErrorKind::kInvalid,
                "meta " + path.string() + ": trace_sha256 must be 64 lowercase hex characters");
  }
  if (meta.generator_config_sha256 && !is_lower_hex_64(*meta.generator_config_sha256)) {
    return fail(ErrorKind::kInvalid, "meta " + path.string() +
                                         ": generator_config_sha256 must be 64 lowercase hex "
                                         "characters");
  }
  return meta;
}

Result<CountTrace> load_trace(const std::filesystem::path& trace_path, std::int64_t max_objects) {
  const auto meta_path = trace_path.parent_path() / "trace.meta.json";
  auto meta_res = load_trace_meta(meta_path);
  if (!meta_res) {
    return std::unexpected(meta_res.error());
  }
  TraceMeta meta = std::move(*meta_res);

  if (max_objects > 0 && meta.n_objects > max_objects) {
    return fail(ErrorKind::kInvalid, "line 0: n_objects " + std::to_string(meta.n_objects) +
                                         " exceeds max_objects " + std::to_string(max_objects));
  }

  auto sha_res = file_sha256(trace_path);
  if (!sha_res) {
    return fail(sha_res.error().kind,
                "line 0: hash trace file " + trace_path.string() + ": " + sha_res.error().message,
                sha_res.error().code);
  }
  if (*sha_res != meta.trace_sha256) {
    return fail(ErrorKind::kInvalid, "line 0: trace_sha256 mismatch: expected " +
                                         meta.trace_sha256 + ", got " + *sha_res);
  }

  const std::size_t max_line_bytes = static_cast<std::size_t>(meta.n_days) * 16U + 4096U;
  LineReader reader;
  if (auto open_res = reader.open(trace_path, max_line_bytes); !open_res) {
    return fail(open_res.error().kind, "line 0: " + open_res.error().message,
                open_res.error().code);
  }

  const std::string expected_header = build_expected_header(meta.n_days);
  auto first_line = reader.next_line();
  if (!first_line) {
    return fail(first_line.error().kind, "line 1: read error: " + first_line.error().message,
                first_line.error().code);
  }
  const std::optional<std::string>& header_opt = *first_line;
  if (!header_opt.has_value()) {
    return fail(ErrorKind::kInvalid, "line 1: missing header");
  }
  if (*header_opt != expected_header) {
    return fail(ErrorKind::kInvalid, "line 1: invalid header: expected \"" + expected_header +
                                         "\", got \"" + *header_opt + "\"");
  }

  // Cap initial reservation regardless of max_objects so metadata alone cannot trigger huge
  // upfront allocations.
  std::vector<TraceRow> rows;
  rows.reserve(static_cast<std::size_t>(std::min(meta.n_objects, kMaxInitialRowReserve)));

  const auto expected_cols = static_cast<std::size_t>(meta.n_days) + 2U;
  std::int64_t line_num = 1;
  for (;;) {
    auto next = reader.next_line();
    if (!next) {
      return fail(next.error().kind,
                  "line " + std::to_string(line_num + 1) + ": read error: " + next.error().message,
                  next.error().code);
    }
    const std::optional<std::string>& line_opt = *next;
    if (!line_opt.has_value()) {
      break;
    }
    ++line_num;
    const std::string& line = *line_opt;
    if (line.empty()) {
      return fail(ErrorKind::kInvalid,
                  "line " + std::to_string(line_num) + ": unexpected empty line");
    }
    if (static_cast<std::int64_t>(rows.size()) >= meta.n_objects) {
      return fail(ErrorKind::kInvalid, "line " + std::to_string(line_num) +
                                           ": object count exceeds meta.n_objects " +
                                           std::to_string(meta.n_objects));
    }
    if (max_objects > 0 && static_cast<std::int64_t>(rows.size()) >= max_objects) {
      return fail(ErrorKind::kInvalid, "line " + std::to_string(line_num) +
                                           ": object count exceeds max_objects " +
                                           std::to_string(max_objects));
    }

    const std::size_t col_count = count_csv_cols(line);
    if (col_count != expected_cols) {
      return fail(ErrorKind::kInvalid, "line " + std::to_string(line_num) + ": expected " +
                                           std::to_string(expected_cols) + " columns, got " +
                                           std::to_string(col_count));
    }
    const auto cols = split_csv(line, expected_cols);

    const std::string_view id = cols[0];
    if (!validate_object_id(id)) {
      return fail(ErrorKind::kInvalid, "line " + std::to_string(line_num) +
                                           ": invalid object_id \"" + std::string(id) + "\"");
    }
    if (!rows.empty()) {
      const std::string_view prev_id = rows.back().id;
      if (id == prev_id) {
        return fail(ErrorKind::kInvalid, "line " + std::to_string(line_num) +
                                             ": duplicate object_id \"" + std::string(id) + "\"");
      }
      if (id < prev_id) {
        return fail(ErrorKind::kInvalid, "line " + std::to_string(line_num) +
                                             ": decreasing object_id \"" + std::string(id) +
                                             "\" <= \"" + std::string(prev_id) + "\"");
      }
    }

    const std::string_view label_class = cols[1];
    if (!validate_label_class(label_class)) {
      return fail(ErrorKind::kInvalid, "line " + std::to_string(line_num) + ": invalid class \"" +
                                           std::string(label_class) + "\"");
    }

    std::vector<std::uint32_t> counts;
    counts.reserve(static_cast<std::size_t>(meta.n_days));
    for (std::int64_t d = 0; d < meta.n_days; ++d) {
      auto count_res = parse_count(cols[2U + static_cast<std::size_t>(d)], line_num, d);
      if (!count_res) {
        return std::unexpected(count_res.error());
      }
      counts.push_back(*count_res);
    }

    rows.push_back(TraceRow{
        .id = std::string(id),
        .label_class = std::string(label_class),
        .counts = std::move(counts),
    });
  }

  if (rows.empty()) {
    return fail(ErrorKind::kInvalid, "line 2: no data rows");
  }
  if (static_cast<std::int64_t>(rows.size()) != meta.n_objects) {
    return fail(ErrorKind::kInvalid, "line " + std::to_string(line_num + 1) + ": object count " +
                                         std::to_string(rows.size()) + " does not match meta " +
                                         std::to_string(meta.n_objects));
  }
  return CountTrace{.meta = std::move(meta), .rows = std::move(rows)};
}

}  // namespace tiering::algo
