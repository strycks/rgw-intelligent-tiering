// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/socket_transition_client.h"

#include <gtest/gtest.h>
#include <sys/poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <iterator>
#include <latch>
#include <mutex>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "tiering/clock.h"
#include "tiering/error.h"
#include "tiering/transition.h"
#include "tiering/transition_protocol.h"

namespace {
struct TestHooks {
  std::atomic<bool> simulate_einprogress{false};
  std::atomic<bool> fail_early_poll{false};
  std::atomic<int> poll_calls{0};
  std::atomic<bool> check_so_error_after_poll{false};
  std::atomic<bool> so_error_called_early{false};
  std::atomic<bool> so_error_called{false};

  std::atomic<bool> hold_first_recv{false};
  std::latch* reply_sent = nullptr;
  std::stop_source* cancel_on_recv = nullptr;
  std::atomic<bool> return_eagain_on_recv{false};

  // The client's send number `sends_before_close` (from 0) waits until the peer has closed.
  std::latch* peer_closed = nullptr;
  std::atomic<int> sends_before_close{0};
  std::atomic<int> send_errno{0};
};

TestHooks& test_hooks() {
  static TestHooks hooks;
  return hooks;
}

template <typename RealPoll>
int run_wrapped_poll(pollfd* fds, nfds_t nfds, RealPoll real) {
  auto& hooks = test_hooks();
  if (hooks.fail_early_poll.load()) {
    int call = hooks.poll_calls.fetch_add(1);
    if (call == 0) {
      for (nfds_t i = 0; i < nfds; ++i) {
        fds[i].revents = 0;
      }
      return 0;
    }
    hooks.fail_early_poll.store(false);
    fds[0].revents = POLLOUT;
    if (nfds > 1) {
      fds[1].revents = 0;
    }
    return 1;
  }
  return real();
}
}  // namespace

// Keep long writes partial even on hosts with large default send buffers, and allow deterministic
// ordering for connect/poll/recv edge-case tests without hooks in production code.
extern "C" {
ssize_t real_send(int, const void*, size_t, int) asm("__real_send");
ssize_t wrapped_send(int, const void*, size_t, int) asm("__wrap_send");

ssize_t wrapped_send(int fd, const void* data, size_t size, int flags) {
  auto& hooks = test_hooks();
  if (hooks.peer_closed != nullptr && hooks.sends_before_close.fetch_sub(1) == 0) {
    hooks.peer_closed->wait();
  }
  if (size > 1024) {
    int small = 1024;
    // SOL_SOCKET/SO_SNDBUF are specified in <sys/socket.h>.
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &small, sizeof(small));  // NOLINT(misc-include-cleaner)
    size = 1;
  }
  const auto n = real_send(fd, data, size, flags);
  if (n < 0) {
    hooks.send_errno.store(errno);
  }
  return n;
}

int real_connect(int, const sockaddr*, socklen_t) asm("__real_connect");
int wrapped_connect(int, const sockaddr*, socklen_t) asm("__wrap_connect");

int wrapped_connect(int fd, const sockaddr* addr, socklen_t len) {
  int rc = real_connect(fd, addr, len);
  if (rc == 0 && test_hooks().simulate_einprogress.exchange(false)) {
    errno = EINPROGRESS;
    return -1;
  }
  return rc;
}

int real_poll(pollfd*, nfds_t, int) asm("__real_poll");
int wrapped_poll(pollfd*, nfds_t, int) asm("__wrap_poll");
int real_poll_chk(pollfd*, nfds_t, int, size_t) asm("__real___poll_chk");
int wrapped_poll_chk(pollfd*, nfds_t, int, size_t) asm("__wrap___poll_chk");

int wrapped_poll(pollfd* fds, nfds_t nfds, int timeout) {
  return run_wrapped_poll(fds, nfds, [&] { return real_poll(fds, nfds, timeout); });
}

int wrapped_poll_chk(pollfd* fds, nfds_t nfds, int timeout, size_t fdslen) {
  return run_wrapped_poll(fds, nfds, [&] { return real_poll_chk(fds, nfds, timeout, fdslen); });
}

int real_getsockopt(int, int, int, void*, socklen_t*) asm("__real_getsockopt");
int wrapped_getsockopt(int, int, int, void*, socklen_t*) asm("__wrap_getsockopt");

int wrapped_getsockopt(int fd, int level, int optname, void* optval, socklen_t* optlen) {
  auto& hooks = test_hooks();
  if (hooks.check_so_error_after_poll.load() &&
      level == SOL_SOCKET &&  // NOLINT(misc-include-cleaner)
      optname == SO_ERROR) {  // NOLINT(misc-include-cleaner)
    hooks.so_error_called.store(true);
    if (hooks.poll_calls.load() < 2) {
      hooks.so_error_called_early.store(true);
    }
  }
  return real_getsockopt(fd, level, optname, optval, optlen);
}

ssize_t real_recv(int, void*, size_t, int) asm("__real_recv");
ssize_t wrapped_recv(int, void*, size_t, int) asm("__wrap_recv");

ssize_t wrapped_recv(int fd, void* data, size_t size, int flags) {
  auto& hooks = test_hooks();
  // Server-side reads pass MSG_WAITALL so only the client triggers this hook.
  if ((flags & MSG_WAITALL) == 0 && hooks.hold_first_recv.exchange(false)) {
    if (hooks.reply_sent != nullptr) {
      hooks.reply_sent->wait();
    }
    if (hooks.cancel_on_recv != nullptr) {
      hooks.cancel_on_recv->request_stop();
    }
    if (hooks.return_eagain_on_recv.exchange(false)) {
      errno = EAGAIN;
      return -1;
    }
  }
  return real_recv(fd, data, size, flags);
}
}

namespace tiering {
namespace {
using namespace std::chrono_literals;

struct Fd {
  explicit Fd(int fd) : value(fd) {}

  Fd(const Fd&) = delete;
  Fd(Fd&&) = delete;
  Fd& operator=(const Fd&) = delete;
  Fd& operator=(Fd&&) = delete;
  int value;

  ~Fd() {
    if (value >= 0) {
      close(value);
    }
  }
};

struct Release {
  std::latch& latch;
  bool done = false;

  explicit Release(std::latch& value) : latch(value) {}

  Release(const Release&) = delete;
  Release& operator=(const Release&) = delete;
  Release(Release&&) = delete;
  Release& operator=(Release&&) = delete;

  void count_down() {
    if (!done) {
      done = true;
      latch.count_down();
    }
  }

  ~Release() { count_down(); }
};

struct ReplyTimeoutClock final : Clock {
  explicit ReplyTimeoutClock(std::latch& received_latch) : received(received_latch) {}

  std::latch& received;
  SystemClock real;
  SteadyTime start = real.steady_now();

  WallTime now() const override { return real.now(); }

  SteadyTime steady_now() const override { return received.try_wait() ? real.steady_now() : start; }

  bool sleep_for(std::chrono::nanoseconds, std::stop_token) override { return false; }

  bool wait_until(std::unique_lock<std::mutex>& lock, std::condition_variable_any& changed,
                  SteadyTime deadline, std::stop_token token,
                  const std::function<bool()>& ready) override {
    return real.wait_until(lock, changed, deadline, std::move(token), ready);
  }
};

struct SocketClient : testing::Test {
  std::string path = "/tmp/tiering-" + std::to_string(getpid()) + ".sock";
  Fd listener{socket(AF_UNIX, SOCK_STREAM, 0)};
  sockaddr_un address{};
  SystemClock clock;
  SocketTransitionClient client{path, clock};
  TransitionRequest request{"job", {{"", "id"}, "key"}, "bucket", "COLD", {}};
  std::stop_source stop;

  void SetUp() override {
    auto& hooks = test_hooks();
    hooks.simulate_einprogress.store(false);
    hooks.fail_early_poll.store(false);
    hooks.poll_calls.store(0);
    hooks.check_so_error_after_poll.store(false);
    hooks.so_error_called_early.store(false);
    hooks.so_error_called.store(false);
    hooks.hold_first_recv.store(false);
    hooks.reply_sent = nullptr;
    hooks.cancel_on_recv = nullptr;
    hooks.return_eagain_on_recv.store(false);
    hooks.peer_closed = nullptr;
    address.sun_family = AF_UNIX;
    std::ranges::copy(path, address.sun_path);
    unlink(path.c_str());
    ASSERT_EQ(bind(listener.value, reinterpret_cast<sockaddr*>(&address), sizeof(address)), 0);
    ASSERT_EQ(listen(listener.value, 0), 0);
  }

  void TearDown() override { unlink(path.c_str()); }

  int accept_peer(int timeout_ms = 5000) {
    pollfd pfd{listener.value, POLLIN, 0};
    while (true) {
      int rc = real_poll(&pfd, 1, timeout_ms);
      if (rc < 0 && errno == EINTR) {
        continue;
      }
      if (rc <= 0) {
        return -1;
      }
      return accept(listener.value, nullptr, nullptr);
    }
  }

  auto serve(const std::vector<std::byte>& bytes, bool cancel = false,
             std::latch* hold_open = nullptr) {
    auto op =
        request.target_storage_class.empty() ? TransitionOp::kDiscover : TransitionOp::kTransition;
    auto expected = encode_transition_request(op, request).value();
    return std::jthread([this, expected, bytes, cancel, hold_open] {
      Fd peer{accept_peer()};
      if (peer.value < 0) {
        FAIL() << "accept failed";
      }
      std::vector<std::byte> input(expected.size());
      ASSERT_EQ(recv(peer.value, input.data(), input.size(), MSG_WAITALL),
                static_cast<ssize_t>(input.size()));
      EXPECT_EQ(input, expected);
      for (auto b : bytes) {
        ASSERT_EQ(send(peer.value, &b, 1, MSG_NOSIGNAL), 1);
      }
      if (cancel) {
        stop.request_stop();
        char tail{};
        EXPECT_EQ(recv(peer.value, &tail, 1, MSG_WAITALL), 0);
      } else if (hold_open != nullptr) {
        hold_open->wait();
      }
    });
  }

  // Calls a peer that sends `bytes` and closes without reading, before the client's send number
  // `sends_before_close`.
  Result<TransitionResponse> call_closing_peer(const std::vector<std::byte>& bytes, bool discover,
                                               int sends_before_close) {
    std::latch closed{1};
    auto& hooks = test_hooks();
    hooks.sends_before_close.store(sends_before_close);
    hooks.peer_closed = &closed;
    std::jthread server([&] {
      Release closed_guard{closed};
      Fd peer{accept_peer()};
      ASSERT_GE(peer.value, 0);
      if (sends_before_close > 0) {
        pollfd readable{peer.value, POLLIN, 0};
        ASSERT_EQ(real_poll(&readable, 1, 5000), 1);
      }
      // real_send, because the hook is only for the client.
      ASSERT_EQ(real_send(peer.value, bytes.data(), bytes.size(), MSG_NOSIGNAL),
                static_cast<ssize_t>(bytes.size()));
      close(std::exchange(peer.value, -1));
    });
    auto sent = request;
    if (discover) {
      sent.target_storage_class.clear();
    }
    auto result = discover ? client.discover(sent, 5s, {}) : client.transition(sent, 5s, {});
    server.join();
    hooks.peer_closed = nullptr;
    return result;
  }

  static auto reply(const std::string& job = "job") {
    TransitionResponse response;
    response.job_id = job;
    response.outcome = TransitionOutcome::kCompleted;
    return encode_transition_response(response).value();
  }
};

TEST_F(SocketClient, ReadsBytewiseAndReleasesDescriptors) {
  auto count = []() {
    return std::ranges::distance(std::filesystem::directory_iterator("/proc/self/fd"));
  };
  auto before = count();
  for (int i = 0; i < 50; ++i) {
    auto server = serve(reply());
    auto result = client.transition(request, 5s, stop.get_token());
    ASSERT_TRUE(result);
    EXPECT_EQ(result->outcome, TransitionOutcome::kCompleted);
  }
  EXPECT_EQ(count(), before);
}

TEST_F(SocketClient, CompleteReplyWinsCancellation) {
  std::latch sent{1};
  auto& hooks = test_hooks();
  hooks.reply_sent = &sent;
  hooks.cancel_on_recv = &stop;
  hooks.return_eagain_on_recv.store(true);
  hooks.hold_first_recv.store(true);
  auto expected = encode_transition_request(TransitionOp::kTransition, request).value();
  auto bytes = reply();
  std::jthread server([&] {
    Release sent_guard{sent};
    Fd peer{accept_peer()};
    ASSERT_GE(peer.value, 0);
    std::vector<std::byte> input(expected.size());
    ASSERT_EQ(recv(peer.value, input.data(), input.size(), MSG_WAITALL),
              static_cast<ssize_t>(input.size()));
    EXPECT_EQ(input, expected);
    ASSERT_EQ(send(peer.value, bytes.data(), bytes.size(), MSG_NOSIGNAL),
              static_cast<ssize_t>(bytes.size()));
    sent_guard.count_down();
    char tail{};
    EXPECT_EQ(recv(peer.value, &tail, 1, MSG_WAITALL), 0);
  });
  auto result = client.transition(request, 5s, stop.get_token());
  ASSERT_TRUE(result);
  EXPECT_EQ(result->outcome, TransitionOutcome::kCompleted);
}

TEST_F(SocketClient, RejectsBrokenRepliesAfterWrite) {
  auto header = reply();
  header.resize(kTransitionHeaderSize);
  auto oversized = header;
  oversized[8] = std::byte{0xff};
  auto just_over = header;
  just_over[8] = std::byte{0};
  just_over[9] = std::byte{0};
  just_over[10] = std::byte{0x10};
  just_over[11] = std::byte{0x01};
  auto wrong_type = header;
  wrong_type[5] = std::byte{kTransitionMsgTransition};
  auto malformed = reply();
  malformed[kTransitionHeaderSize] = std::byte{0xff};

  struct Case {
    std::vector<std::byte> bytes;
    const char* message;
    bool keep_open;
  };

  const std::vector<Case> cases = {
      {header, "unexpected EOF", false},
      {oversized, "payload exceeds maximum permitted size", true},
      {just_over, "payload exceeds maximum permitted size", true},
      {wrong_type, "invalid response type", true},
      {malformed, "invalid response outcome code", false},
      {reply("wrong"), "response job_id mismatch", false},
  };
  auto check = [&](bool discover) {
    for (const auto& c : cases) {
      std::latch done{1};
      auto server = serve(c.bytes, false, c.keep_open ? &done : nullptr);
      auto result =
          discover ? client.discover(request, 5s, {}) : client.transition(request, 5s, {});
      done.count_down();
      ASSERT_FALSE(result);
      EXPECT_EQ(result.error().kind, discover ? ErrorKind::kTransient : ErrorKind::kUnknownOutcome);
      EXPECT_EQ(result.error().message, c.message);
    }
  };
  check(false);
  request.target_storage_class.clear();
  check(true);
}

TEST_F(SocketClient, ReadsWaitingReplyWhenSendFails) {
  TransitionResponse overloaded;
  overloaded.outcome = TransitionOutcome::kOverloaded;
  const auto bytes = encode_transition_response(overloaded).value();
  // A key this long makes the client send in more than one step.
  request.object.storage_key = std::string(1024, 'k');

  for (bool discover : {false, true}) {
    for (int sends_before_close : {0, 1}) {
      SCOPED_TRACE(testing::Message()
                   << "discover=" << discover << " sends=" << sends_before_close);
      auto result = call_closing_peer(bytes, discover, sends_before_close);
      ASSERT_TRUE(result) << result.error().message;
      EXPECT_EQ(result->outcome, TransitionOutcome::kOverloaded);
    }
  }
}

TEST_F(SocketClient, KeepsSendErrorWithoutValidReply) {
  auto truncated = reply();
  truncated.pop_back();
  request.object.storage_key = std::string(1024, 'k');

  for (const auto& bytes : {std::vector<std::byte>{}, truncated, reply("wrong")}) {
    for (bool discover : {false, true}) {
      for (int sends_before_close : {0, 1}) {
        SCOPED_TRACE(testing::Message() << "reply bytes=" << bytes.size() << " discover="
                                        << discover << " sends=" << sends_before_close);
        auto result = call_closing_peer(bytes, discover, sends_before_close);
        ASSERT_FALSE(result);
        EXPECT_TRUE(result.error().message.starts_with("write request frame"));
        EXPECT_EQ(result.error().code, test_hooks().send_errno.load());
        // Only a transition that was partly sent can still be running.
        EXPECT_EQ(result.error().kind, !discover && sends_before_close > 0
                                           ? ErrorKind::kUnknownOutcome
                                           : ErrorKind::kTransient);
      }
    }
  }
}

TEST_F(SocketClient, StopWhileReadingAfterFailedSendIsReported) {
  request.object.storage_key = std::string(1024, 'k');
  auto& hooks = test_hooks();

  for (int sends_before_close : {0, 1}) {
    SCOPED_TRACE(testing::Message() << "sends=" << sends_before_close);
    std::stop_source cancel;
    std::latch closed{1};
    std::latch done{1};
    hooks.sends_before_close.store(sends_before_close);
    hooks.peer_closed = &closed;
    hooks.cancel_on_recv = &cancel;
    hooks.return_eagain_on_recv.store(true);
    hooks.hold_first_recv.store(true);
    // This peer only stops reading, so the client's send fails but its read has to wait.
    std::jthread server([&] {
      Release closed_guard{closed};
      Fd peer{accept_peer()};
      ASSERT_GE(peer.value, 0);
      if (sends_before_close > 0) {
        pollfd readable{peer.value, POLLIN, 0};
        ASSERT_EQ(real_poll(&readable, 1, 5000), 1);
      }
      ASSERT_EQ(shutdown(peer.value, SHUT_RD), 0);
      closed_guard.count_down();
      done.wait();
    });
    auto result = client.transition(request, 5s, cancel.get_token());
    done.count_down();
    server.join();
    hooks.peer_closed = nullptr;
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code, ECANCELED);
    EXPECT_EQ(result.error().kind,
              sends_before_close > 0 ? ErrorKind::kUnknownOutcome : ErrorKind::kCancelled);
  }
}

TEST_F(SocketClient, DiscoverFailureIsNotMisclassifiedAsCancelledOnConcurrentStop) {
  request.target_storage_class.clear();
  std::latch sent{1};
  auto& hooks = test_hooks();
  hooks.reply_sent = &sent;
  hooks.cancel_on_recv = &stop;
  hooks.hold_first_recv.store(true);
  auto expected = encode_transition_request(TransitionOp::kDiscover, request).value();
  auto bytes = reply("wrong");
  std::jthread server([&] {
    Release sent_guard{sent};
    Fd peer{accept_peer()};
    ASSERT_GE(peer.value, 0);
    std::vector<std::byte> input(expected.size());
    ASSERT_EQ(recv(peer.value, input.data(), input.size(), MSG_WAITALL),
              static_cast<ssize_t>(input.size()));
    ASSERT_EQ(send(peer.value, bytes.data(), bytes.size(), MSG_NOSIGNAL),
              static_cast<ssize_t>(bytes.size()));
    sent_guard.count_down();
    char tail{};
    EXPECT_EQ(recv(peer.value, &tail, 1, MSG_WAITALL), 0);
  });
  auto result = client.discover(request, 5s, stop.get_token());
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error().kind, ErrorKind::kTransient);
  EXPECT_EQ(result.error().message, "response job_id mismatch");
}

TEST_F(SocketClient, DialWaitsForSocketEventsBeforeReadingSoError) {
  auto& hooks = test_hooks();
  hooks.simulate_einprogress.store(true);
  hooks.fail_early_poll.store(true);
  hooks.check_so_error_after_poll.store(true);
  auto server = serve(reply());
  auto result = client.transition(request, 5s, {});
  ASSERT_TRUE(result);
  EXPECT_GE(hooks.poll_calls.load(), 2);
  EXPECT_TRUE(hooks.so_error_called.load());
  EXPECT_FALSE(hooks.so_error_called_early.load());
}

TEST_F(SocketClient, StopInterruptsSilentPeer) {
  for (auto limit : {std::chrono::nanoseconds::max(), std::chrono::nanoseconds(1h)}) {
    stop = std::stop_source{};
    auto server = serve({}, true);
    auto result = client.transition(request, limit, stop.get_token());
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().kind, ErrorKind::kUnknownOutcome);
  }
  request.target_storage_class.clear();
  stop = std::stop_source{};
  auto server = serve({}, true);
  auto result = client.discover(request, 1h, stop.get_token());
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error().kind, ErrorKind::kCancelled);
  EXPECT_EQ(result.error().code, ECANCELED);
}

TEST_F(SocketClient, TimesOutWaitingForReply) {
  auto wait_silent = [&](bool discover) {
    std::latch received{1};
    std::latch done{1};
    bool got_request = false;
    auto op = discover ? TransitionOp::kDiscover : TransitionOp::kTransition;
    auto expected = encode_transition_request(op, request).value();
    std::jthread server([&] {
      Release received_guard{received};
      Fd peer{accept_peer()};
      ASSERT_GE(peer.value, 0);
      std::vector<std::byte> input(expected.size());
      ASSERT_EQ(recv(peer.value, input.data(), input.size(), MSG_WAITALL),
                static_cast<ssize_t>(input.size()));
      got_request = true;
      received_guard.count_down();
      done.wait();
    });
    // Start the timeout clock only after the server has the full request.
    ReplyTimeoutClock timeout_clock(received);
    SocketTransitionClient timed_client(path, timeout_clock);
    auto result = discover ? timed_client.discover(request, 50ms, {})
                           : timed_client.transition(request, 50ms, {});
    done.count_down();
    server.join();
    EXPECT_TRUE(got_request);
    return result;
  };
  auto transition_result = wait_silent(false);
  ASSERT_FALSE(transition_result);
  EXPECT_EQ(transition_result.error().kind, ErrorKind::kUnknownOutcome);
  EXPECT_EQ(transition_result.error().code, ETIMEDOUT);
  request.target_storage_class.clear();
  auto discover_result = wait_silent(true);
  ASSERT_FALSE(discover_result);
  EXPECT_EQ(discover_result.error().kind, ErrorKind::kTransient);
  EXPECT_EQ(discover_result.error().code, ETIMEDOUT);
}

TEST_F(SocketClient, StopBeforeSendIsSafe) {
  stop.request_stop();
  auto cancelled = client.transition(request, 1s, stop.get_token());
  ASSERT_FALSE(cancelled);
  EXPECT_EQ(cancelled.error().kind, ErrorKind::kCancelled);
  EXPECT_EQ(cancelled.error().code, ECANCELED);
  auto expired = client.transition(request, 0s, {});
  ASSERT_FALSE(expired);
  EXPECT_EQ(expired.error().kind, ErrorKind::kTransient);
  EXPECT_EQ(expired.error().code, ETIMEDOUT);
}

TEST_F(SocketClient, StopAfterPartialWriteIsUncertain) {
  request.object.storage_key.assign(4096, 'x');
  std::latch client_done{1};
  std::jthread server([&] {
    Fd peer{accept_peer()};
    ASSERT_GE(peer.value, 0);
    char b{};
    ASSERT_EQ(recv(peer.value, &b, 1, 0), 1);
    stop.request_stop();
    client_done.wait();
  });
  auto result = client.transition(request, 5s, stop.get_token());
  client_done.count_down();
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error().kind, ErrorKind::kUnknownOutcome);
  EXPECT_EQ(result.error().code, ECANCELED);
}

struct DialClock final : Clock {
  mutable std::latch started{3};
  SystemClock real;

  WallTime now() const override { return real.now(); }

  SteadyTime steady_now() const override {
    if (!started.try_wait()) {
      started.count_down();
    }
    return real.steady_now();
  }

  bool sleep_for(std::chrono::nanoseconds, std::stop_token) override { return false; }

  bool wait_until(std::unique_lock<std::mutex>& lock, std::condition_variable_any& changed,
                  SteadyTime deadline, std::stop_token token,
                  const std::function<bool()>& ready) override {
    return real.wait_until(lock, changed, deadline, std::move(token), ready);
  }
};

TEST_F(SocketClient, FullListenQueueHonorsConnectLimitAndStop) {
  Fd filler{socket(AF_UNIX, SOCK_STREAM, 0)};
  ASSERT_GE(filler.value, 0);
  ASSERT_EQ(connect(filler.value, reinterpret_cast<sockaddr*>(&address), sizeof(address)), 0);
  SocketTransitionClient limited(path, clock, 10ms);
  auto result = limited.transition(request, 5s, {});
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error().kind, ErrorKind::kTransient);
  EXPECT_EQ(result.error().code, ETIMEDOUT);
  DialClock observed;
  SocketTransitionClient waiting(path, observed);
  std::jthread cancel([&] {
    observed.started.wait();
    stop.request_stop();
  });
  auto cancelled = waiting.transition(request, 5s, stop.get_token());
  ASSERT_FALSE(cancelled);
  EXPECT_EQ(cancelled.error().kind, ErrorKind::kCancelled);
  EXPECT_EQ(cancelled.error().code, ECANCELED);
}
}  // namespace
}  // namespace tiering
