// SPDX-License-Identifier: LGPL-2.1-or-later

#include "json_line.h"

#include <sys/types.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>

namespace rgw::tier::transition {

namespace {

char hex_digit(uint8_t nibble) {
  return (nibble < 10) ? static_cast<char>('0' + nibble) : static_cast<char>('a' + (nibble - 10));
}

}  // namespace

std::string escape_json_string(std::string_view s) {
  std::string out;
  out.reserve(s.size() + 4);
  for (unsigned char c : s) {
    switch (c) {
      case '"':
        out.append(R"(\")");
        break;
      case '\\':
        out.append(R"(\\)");
        break;
      case '\b':
        out.append(R"(\b)");
        break;
      case '\f':
        out.append(R"(\f)");
        break;
      case '\n':
        out.append(R"(\n)");
        break;
      case '\r':
        out.append(R"(\r)");
        break;
      case '\t':
        out.append(R"(\t)");
        break;
      default:
        if (c < 0x20) {
          out.append(R"(\u00)");
          out.push_back(hex_digit((c >> 4) & 0x0f));
          out.push_back(hex_digit(c & 0x0f));
        } else {
          out.push_back(static_cast<char>(c));
        }
        break;
    }
  }
  return out;
}

int JsonLineWriter::write_line(std::string_view line) noexcept {
  std::string buf;
  try {
    buf.reserve(line.size() + 1);
    buf.append(line);
    buf.push_back('\n');
  } catch (...) {
    return -ENOMEM;
  }

  std::lock_guard<std::mutex> lock(mutex_);
  const char* ptr = buf.data();
  size_t rem = buf.size();
  while (rem > 0) {
    ssize_t n = ::write(fd_, ptr, rem);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      return -errno;
    }
    ptr += n;
    rem -= static_cast<size_t>(n);
  }
  return 0;
}

std::string format_ready_event_json(std::string_view version, size_t worker_threads,
                                    std::string_view socket_path, bool test_hooks) {
  std::ostringstream oss;
  oss << R"({"event":"ready","version":")" << escape_json_string(version)
      << R"(","worker_threads":)" << worker_threads << R"(,"socket_path":")"
      << escape_json_string(socket_path) << R"(","test_hooks":)" << (test_hooks ? "true" : "false")
      << "}";
  return oss.str();
}

std::string format_shutdown_forced_json(size_t inflight) {
  std::ostringstream oss;
  oss << R"({"event":"shutdown_forced","inflight":)" << inflight << "}";
  return oss.str();
}

}  // namespace rgw::tier::transition
