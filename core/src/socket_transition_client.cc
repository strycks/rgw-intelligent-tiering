// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/socket_transition_client.h"

#include <sys/eventfd.h>
#include <sys/poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <stop_token>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "tiering/clock.h"
#include "tiering/error.h"
#include "tiering/transition.h"
#include "tiering/transition_protocol.h"

namespace tiering {
namespace {
using namespace std::chrono;

struct Descriptor {
  explicit Descriptor(int value) : fd(value) {}

  Descriptor(const Descriptor&) = delete;
  Descriptor& operator=(const Descriptor&) = delete;
  Descriptor(Descriptor&&) = delete;
  Descriptor& operator=(Descriptor&&) = delete;

  ~Descriptor() {
    if (fd >= 0) {
      close(fd);
    }
  }

  int fd;
};

SteadyTime deadline(SteadyTime now, nanoseconds limit) {
  if (limit <= 0ns) {
    return now;
  }
  return now > SteadyTime::max() - limit ? SteadyTime::max() : now + limit;
}

struct Exchange {
  const Clock& clock;
  std::stop_token stop;
  SteadyTime end;
  int socket;
  int wake;
  bool uncertain = false;

  std::unexpected<Error> error(std::string message, ErrorKind kind, int code = 0) const {
    if (code != 0) {
      message += ": " + std::generic_category().message(code);
    }
    return fail(uncertain ? ErrorKind::kUnknownOutcome : kind, std::move(message), code);
  }

  Result<void> check(SteadyTime until) const {
    if (stop.stop_requested()) {
      return error("cancelled", ErrorKind::kCancelled, ECANCELED);
    }
    if (clock.steady_now() >= until) {
      return error("deadline exceeded", ErrorKind::kTransient, ETIMEDOUT);
    }
    return {};
  }

  Result<void> wait(short events, SteadyTime until) const {
    while (true) {
      auto now = clock.steady_now();
      if (stop.stop_requested()) {
        return error("cancelled", ErrorKind::kCancelled, ECANCELED);
      }
      if (now >= until) {
        return error("deadline exceeded", ErrorKind::kTransient, ETIMEDOUT);
      }
      auto remaining = until - now;
      auto ms = ceil<milliseconds>(remaining).count();
      // A full Unix listen queue gives EAGAIN without starting a connection. The
      // unconnected socket polls writable immediately, so only wait on the stop fd.
      pollfd descriptors[] = {{events == 0 ? -1 : socket, events, 0}, {wake, POLLIN, 0}};
      int rc = poll(descriptors, 2,
                    static_cast<int>(std::min<std::int64_t>(ms, events == 0 ? 5 : INT_MAX)));
      if (rc < 0) {
        if (errno == EINTR) {
          continue;
        }
        return error("poll", ErrorKind::kTransient, errno);
      }
      if (events == 0 || descriptors[0].revents != 0) {
        return {};
      }
    }
  }

  Result<void> dial(const sockaddr_un& address, SteadyTime until) const {
    while (true) {
      if (auto ok = check(until); !ok) {
        return ok;
      }
      if (connect(socket, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0) {
        return {};
      }
      int code = errno;
      if (code == EAGAIN || code == EINTR) {
        if (code == EAGAIN) {
          if (auto ok = wait(0, until); !ok) {
            return ok;
          }
        }
        continue;
      }
      if (code == EISCONN) {
        return {};
      }
      if (code != EINPROGRESS && code != EALREADY) {
        return error("dial daemon socket", ErrorKind::kTransient, code);
      }
      if (auto ok = wait(POLLOUT, until); !ok) {
        return ok;
      }
      if (auto ok = check(until); !ok) {
        return ok;
      }
      socklen_t size = sizeof(code);
      // SOL_SOCKET/SO_ERROR are specified in <sys/socket.h>.
      if (getsockopt(socket, SOL_SOCKET, SO_ERROR, &code,  // NOLINT(misc-include-cleaner)
                     &size) < 0) {
        return error("getsockopt", ErrorKind::kTransient, errno);
      }
      if (code != 0) {
        return error("dial daemon socket", ErrorKind::kTransient, code);
      }
      return {};
    }
  }

  Result<void> write_frame(std::span<const std::byte> data, bool transition) {
    while (!data.empty()) {
      if (auto ok = check(end); !ok) {
        return ok;
      }
      auto n = send(socket, data.data(), data.size(), MSG_NOSIGNAL);
      if (n > 0) {
        uncertain = transition;
        data = data.subspan(static_cast<size_t>(n));
      } else if (n < 0 && errno == EAGAIN) {
        if (auto ok = wait(POLLOUT, end); !ok) {
          return ok;
        }
      } else if (n == 0 || errno != EINTR) {
        return error("write request frame", ErrorKind::kTransient, n == 0 ? EPIPE : errno);
      }
    }
    return {};
  }

  Result<void> read_exact(std::span<std::byte> data) const {
    // One last nonblocking drain closes the race between EAGAIN and a concurrent stop.
    Result<void> ready;
    while (!data.empty()) {
      auto n = recv(socket, data.data(), data.size(), 0);
      if (n > 0) {
        data = data.subspan(static_cast<size_t>(n));
      } else if (n == 0) {
        return error("unexpected EOF", ErrorKind::kTransient);
      } else if (errno == EAGAIN) {
        if (!ready) {
          return ready;
        }
        ready = wait(POLLIN, end);
        if (!ready && ready.error().code != ECANCELED && ready.error().code != ETIMEDOUT) {
          return ready;
        }
      } else if (errno != EINTR) {
        return error("read response frame", ErrorKind::kTransient, errno);
      }
    }
    return {};
  }

  Result<TransitionResponse> read_reply(const std::string& job) const {
    std::array<std::byte, kTransitionHeaderSize> bytes{};
    if (auto ok = read_exact(bytes); !ok) {
      return std::unexpected(ok.error());
    }
    auto header = decode_transition_header(bytes);
    if (!header || header->msg_type != kTransitionMsgResponse) {
      return error(header ? "invalid response type" : header.error().message,
                   ErrorKind::kTransient);
    }
    std::vector<std::byte> frame;
    frame.reserve(bytes.size() + header->payload_len);
    frame.insert(frame.end(), bytes.begin(), bytes.end());
    frame.resize(bytes.size() + header->payload_len);
    if (auto ok = read_exact(std::span(frame).subspan(bytes.size())); !ok) {
      return std::unexpected(ok.error());
    }
    auto response = decode_transition_response(frame);
    if (!response) {
      return error(response.error().message, ErrorKind::kTransient);
    }
    if (!response->job_id.empty() && response->job_id != job) {
      return error("response job_id mismatch", ErrorKind::kTransient);
    }
    return response;
  }
};
}  // namespace

SocketTransitionClient::SocketTransitionClient(std::string path, const Clock& clock,
                                               nanoseconds timeout)
    : path_(std::move(path)), clock_(clock), connect_timeout_(timeout > 0ns ? timeout : 5s) {}

Result<TransitionResponse> SocketTransitionClient::discover(const TransitionRequest& request,
                                                            nanoseconds timeout,
                                                            std::stop_token stop) {
  return call(TransitionOp::kDiscover, request, timeout, stop);
}

Result<TransitionResponse> SocketTransitionClient::transition(const TransitionRequest& request,
                                                              nanoseconds timeout,
                                                              std::stop_token stop) {
  return call(TransitionOp::kTransition, request, timeout, stop);
}

Result<TransitionResponse> SocketTransitionClient::call(TransitionOp op,
                                                        const TransitionRequest& request,
                                                        nanoseconds timeout,
                                                        const std::stop_token& stop) const {
  auto start = clock_.steady_now();
  if (stop.stop_requested()) {
    return fail(ErrorKind::kCancelled, "cancelled", ECANCELED);
  }
  auto frame = encode_transition_request(op, request);
  if (!frame) {
    return fail(ErrorKind::kTransient, "encode request: " + frame.error().message);
  }
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  if (path_.empty() || path_.size() >= sizeof(address.sun_path) || path_.contains('\0')) {
    return fail(ErrorKind::kTransient, "invalid socket path");
  }
  std::ranges::copy(path_, address.sun_path);
  Descriptor sock(socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
  if (sock.fd < 0) {
    return fail(ErrorKind::kTransient, "socket", errno);
  }
  Descriptor wake(eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC));
  if (wake.fd < 0) {
    return fail(ErrorKind::kTransient, "eventfd", errno);
  }
  std::stop_callback callback(stop, [&wake] {
    while (eventfd_write(wake.fd, 1) < 0 && errno == EINTR) {
    }
  });
  Exchange exchange{clock_, stop, deadline(start, timeout), sock.fd, wake.fd};
  if (auto ok = exchange.dial(address, deadline(start, std::min(timeout, connect_timeout_))); !ok) {
    return std::unexpected(ok.error());
  }
  if (auto ok = exchange.write_frame(*frame, op == TransitionOp::kTransition); !ok) {
    // A full daemon answers and closes without reading the request, so its answer can already be
    // waiting when the send fails. Without a valid answer, report the send error. Report a stop as
    // such, so that a call cancelled before any byte was sent does not count as a daemon failure.
    if (ok.error().code == EPIPE || ok.error().code == ECONNRESET) {
      auto reply = exchange.read_reply(request.job_id);
      if (reply || reply.error().code == ECANCELED) {
        return reply;
      }
    }
    return std::unexpected(ok.error());
  }

  return exchange.read_reply(request.job_id);
}
}  // namespace tiering
