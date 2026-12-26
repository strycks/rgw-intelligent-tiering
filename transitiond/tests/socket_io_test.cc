// SPDX-License-Identifier: LGPL-2.1-or-later

#include "daemon/socket_io.h"

#include <fcntl.h>
#include <gtest/gtest.h>
#include <pthread.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <latch>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace rgw::tier::transition {

namespace {

void empty_sig_handler(int) {}

}  // namespace

TEST(SocketIo, PartialBeforeDeadline) {
  int sv[2];
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);

  std::jthread writer([&]() {
    uint8_t chunk1[] = {1, 2, 3};
    uint8_t chunk2[] = {4, 5, 6, 7};
    [[maybe_unused]] auto w1 = write(sv[1], chunk1, sizeof(chunk1));
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    [[maybe_unused]] auto w2 = write(sv[1], chunk2, sizeof(chunk2));
  });

  uint8_t buf[7];
  auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  ssize_t n = read_exact(sv[0], buf, sizeof(buf), deadline);
  writer.join();

  ASSERT_EQ(n, 7);
  for (int i = 0; i < 7; ++i) {
    ASSERT_EQ(buf[i], i + 1);
  }

  close(sv[0]);
  close(sv[1]);
}

TEST(SocketIo, SocketpairEof) {
  int sv[2];
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);

  uint8_t chunk[] = {1, 2, 3};
  [[maybe_unused]] auto w3 = write(sv[1], chunk, sizeof(chunk));
  close(sv[1]);

  uint8_t buf[10];
  auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  ssize_t n = read_exact(sv[0], buf, sizeof(buf), deadline);
  ASSERT_EQ(n, 0);  // Premature EOF returns 0

  close(sv[0]);
}

TEST(SocketIo, DeadlineAlreadyPassed) {
  int sv[2];
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);

  // Write data into socket
  uint8_t data[] = "available";
  [[maybe_unused]] auto w4 = write(sv[1], data, sizeof(data));

  // Deadline in the past
  auto deadline = std::chrono::steady_clock::now() - std::chrono::milliseconds(1);
  uint8_t buf[10];
  ssize_t n = read_exact(sv[0], buf, sizeof(buf), deadline);
  ASSERT_EQ(n, -ETIMEDOUT);

  close(sv[0]);
  close(sv[1]);
}

TEST(SocketIo, SlowSenderTimeout) {
  int sv[2];
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);

  std::atomic<bool> stop_writer{false};
  std::jthread writer([&]() {
    uint8_t b = 0xAA;
    while (!stop_writer.load()) {
      [[maybe_unused]] auto w5 = write(sv[1], &b, 1);
      std::this_thread::sleep_for(std::chrono::milliseconds(60));
    }
  });

  auto start = std::chrono::steady_clock::now();
  auto deadline = start + std::chrono::milliseconds(100);
  uint8_t buf[8];
  ssize_t n = read_exact(sv[0], buf, sizeof(buf), deadline);
  auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - start)
                        .count();

  stop_writer.store(true);
  writer.join();

  ASSERT_EQ(n, -ETIMEDOUT);
  // Generous upper bound to survive scheduling pauses under heavy load.
  ASSERT_GE(elapsed_ms, 100);
  ASSERT_LT(elapsed_ms, 5000);

  close(sv[0]);
  close(sv[1]);
}

TEST(SocketIo, SharedDeadlineHeaderAndPayload) {
  int sv[2];
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);

  std::latch hdr_written(1);
  std::mutex stop_mu;
  std::condition_variable stop_cv;
  bool stop_writer = false;
  std::jthread writer([&]() {
    // Send 12 byte header immediately
    uint8_t hdr[12] = {0};
    [[maybe_unused]] auto w6 = write(sv[1], hdr, 12);
    hdr_written.count_down();
    // Then slow payload: 1 byte every 200 ms (at most 6 bytes before the 1200 ms deadline).
    uint8_t b = 0xBB;
    std::unique_lock lock(stop_mu);
    while (!stop_cv.wait_for(lock, std::chrono::milliseconds(200), [&] { return stop_writer; })) {
      [[maybe_unused]] auto w7 = write(sv[1], &b, 1);
    }
  });

  hdr_written.wait();
  auto start = std::chrono::steady_clock::now();
  auto deadline = start + std::chrono::milliseconds(1200);

  uint8_t hdr_buf[12];
  ssize_t n1 = read_exact(sv[0], hdr_buf, 12, deadline);
  ASSERT_EQ(n1, 12);

  uint8_t payload_buf[16];
  ssize_t n2 = read_exact(sv[0], payload_buf, 16, deadline);
  auto total_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now() - start)
                      .count();

  {
    const std::scoped_lock lock(stop_mu);
    stop_writer = true;
  }
  stop_cv.notify_all();
  writer.join();

  ASSERT_EQ(n2, -ETIMEDOUT);
  ASSERT_LT(total_ms, 5000);

  close(sv[0]);
  close(sv[1]);
}

TEST(SocketIo, EintrDoesNotResetDeadline) {
  struct sigaction sa;
  std::memset(&sa, 0, sizeof(sa));
  sa.sa_handler = empty_sig_handler;
  sigemptyset(&sa.sa_mask);
  // Do NOT set SA_RESTART so signals interrupt poll/read
  sa.sa_flags = 0;
  sigaction(SIGUSR1, &sa, nullptr);

  int sv[2];
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);

  std::latch killer_started(1);
  std::mutex stop_mu;
  std::condition_variable stop_cv;
  bool stop_killer = false;
  pthread_t reader_tid = pthread_self();

  std::jthread killer([&]() {
    killer_started.count_down();
    std::unique_lock lock(stop_mu);
    while (!stop_cv.wait_for(lock, std::chrono::milliseconds(30), [&] { return stop_killer; })) {
      pthread_kill(reader_tid, SIGUSR1);
    }
  });

  killer_started.wait();
  auto start = std::chrono::steady_clock::now();
  auto deadline = start + std::chrono::milliseconds(200);

  uint8_t buf[10];
  ssize_t n = read_exact(sv[0], buf, sizeof(buf), deadline);
  auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - start)
                        .count();

  {
    const std::scoped_lock lock(stop_mu);
    stop_killer = true;
  }
  stop_cv.notify_all();
  killer.join();

  ASSERT_EQ(n, -ETIMEDOUT);
  ASSERT_GE(elapsed_ms, 200);
  ASSERT_LT(elapsed_ms, 5000);

  close(sv[0]);
  close(sv[1]);
}

TEST(SocketIo, SlowReceiverTimeout) {
  int sv[2];
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);

  // Buffer large enough to fill socket buffers (8 MiB)
  const size_t k_size = size_t{8} * 1024 * 1024;
  std::vector<uint8_t> data(k_size, 0x55);

  auto start = std::chrono::steady_clock::now();
  auto deadline = start + std::chrono::milliseconds(100);
  ssize_t n = write_all(sv[1], data.data(), data.size(), deadline);
  auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - start)
                        .count();

  ASSERT_EQ(n, -ETIMEDOUT);
  ASSERT_GE(elapsed_ms, 100);
  ASSERT_LT(elapsed_ms, 5000);

  close(sv[0]);
  close(sv[1]);
}

TEST(SocketIo, ReceiverSlowButFinishesBeforeDeadline) {
  int sv[2];
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);

  const size_t k_size = size_t{1024} * 1024;  // 1 MiB
  std::vector<uint8_t> data(k_size, 0x33);

  std::jthread reader([&]() {
    std::vector<uint8_t> r_buf(size_t{64} * 1024);
    size_t total = 0;
    while (total < k_size) {
      ssize_t r = read(sv[0], r_buf.data(), r_buf.size());
      if (r <= 0) {
        break;
      }
      total += r;
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
  });

  auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  ssize_t n = write_all(sv[1], data.data(), data.size(), deadline);
  reader.join();

  ASSERT_EQ(n, static_cast<ssize_t>(k_size));

  close(sv[0]);
  close(sv[1]);
}

TEST(SocketIo, WriteToClosedPeerEpipe) {
  signal(SIGPIPE, SIG_IGN);

  int sv[2];
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);
  close(sv[0]);  // Close reader immediately

  uint8_t data[] = "test data";
  auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  ssize_t n = write_all(sv[1], data, sizeof(data), deadline);
  ASSERT_EQ(n, -EPIPE);

  close(sv[1]);
}

TEST(SocketIo, PrepareAndCleanupSocket) {
  const std::string tmp_sock = "/tmp/test_transition_socket_" + std::to_string(getpid()) + ".sock";
  const std::string tmp_reg = "/tmp/test_transition_regular_" + std::to_string(getpid()) + ".txt";
  const std::string tmp_sym = "/tmp/test_transition_symlink_" + std::to_string(getpid()) + ".lnk";

  unlink(tmp_sock.c_str());
  unlink(tmp_reg.c_str());
  unlink(tmp_sym.c_str());

  // 1. Regular file exists at socket path -> prepare must refuse to unlink
  int fd_reg = open(tmp_reg.c_str(), O_CREAT | O_WRONLY, 0600);
  ASSERT_TRUE(fd_reg >= 0);
  close(fd_reg);

  SocketIdentity id;
  std::string err;
  int res = prepare_listen_socket(tmp_reg, 0660, 16, &id, &err);
  ASSERT_EQ(res, -EEXIST);
  unlink(tmp_reg.c_str());

  // 2. Prepare new socket cleanly
  int listen_fd = prepare_listen_socket(tmp_sock, 0660, 16, &id, &err);
  ASSERT_TRUE(listen_fd >= 0);
  ASSERT_TRUE(id.ino > 0);

  struct stat st;
  ASSERT_EQ(stat(tmp_sock.c_str(), &st), 0);
  ASSERT_EQ(st.st_ino, id.ino);

  // 3. Stale socket at path: calling prepare again must unlink the stale socket and rebind
  close(listen_fd);
  SocketIdentity id2;
  int listen_fd2 = prepare_listen_socket(tmp_sock, 0660, 16, &id2, &err);
  ASSERT_TRUE(listen_fd2 >= 0);
  ASSERT_TRUE(id2.ino > 0);

  // 4. Inode safe cleanup: cleaning up with mismatched id must NOT remove socket
  SocketIdentity mismatched_id = id2;
  mismatched_id.ino += 99999;
  cleanup_listen_socket(tmp_sock, mismatched_id);
  ASSERT_EQ(stat(tmp_sock.c_str(), &st), 0);  // still exists!

  // Cleanup with matching id removes the socket
  close(listen_fd2);
  cleanup_listen_socket(tmp_sock, id2);
  ASSERT_NE(stat(tmp_sock.c_str(), &st), 0);  // removed
}

}  // namespace rgw::tier::transition
