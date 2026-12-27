// SPDX-License-Identifier: LGPL-2.1-or-later

#ifndef RGW_TIER_TRANSITION_DAEMON_JSON_LINE_H_
#define RGW_TIER_TRANSITION_DAEMON_JSON_LINE_H_

#include <cstddef>
#include <mutex>
#include <string>
#include <string_view>

namespace rgw::tier::transition {

// Full JSON string escaping: \" \\ \b \f \n \r \t, other bytes < 0x20 as \u00XX.
// Bytes >= 0x80 pass through unchanged (inputs are validated UTF-8/ASCII upstream).
std::string escape_json_string(std::string_view s);

// Share a writer between producers so records larger than PIPE_BUF stay intact.
class JsonLineWriter {
 public:
  explicit JsonLineWriter(int fd) : fd_(fd) {}

  int write_line(std::string_view line) noexcept;

 private:
  int fd_;
  std::mutex mutex_;
};

// Formats the daemon startup "ready" event JSON.
std::string format_ready_event_json(std::string_view version, size_t worker_threads,
                                    std::string_view socket_path, bool test_hooks);

// Formats the daemon forced shutdown event JSON with inflight count.
std::string format_shutdown_forced_json(size_t inflight);

}  // namespace rgw::tier::transition

#endif  // RGW_TIER_TRANSITION_DAEMON_JSON_LINE_H_
