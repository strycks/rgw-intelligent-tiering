// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/ingress/socket.h"

#include <gtest/gtest.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>

#include <array>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "tiering/error.h"
#include "tiering/ingress/config.h"
#include "tiering/ingress/process_lock.h"

namespace tiering::ingress {
namespace {

class ShortTempDir {
 public:
  explicit ShortTempDir(std::string_view tag) {
    std::string tmpl = "/tmp/ti-" + std::string(tag) + "-XXXXXX";
    char* created = ::mkdtemp(tmpl.data());
    if (created == nullptr) {
      throw std::runtime_error("mkdtemp failed");
    }
    path_ = created;
  }

  ~ShortTempDir() {
    if (!path_.empty()) {
      std::filesystem::remove_all(path_);
    }
  }

  ShortTempDir(const ShortTempDir&) = delete;
  ShortTempDir& operator=(const ShortTempDir&) = delete;
  ShortTempDir(ShortTempDir&&) = delete;
  ShortTempDir& operator=(ShortTempDir&&) = delete;

  const std::filesystem::path& path() const noexcept { return path_; }

 private:
  std::filesystem::path path_;
};

void send_datagram(const std::filesystem::path& target, const std::vector<std::byte>& bytes) {
  const int fd = ::socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  ASSERT_GE(fd, 0);

  struct sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  const std::string path_str = target.string();
  ASSERT_LT(path_str.size(), sizeof(addr.sun_path));
  std::memcpy(addr.sun_path, path_str.data(), path_str.size() + 1);
  const auto addr_len =
      static_cast<socklen_t>(offsetof(struct sockaddr_un, sun_path) + path_str.size() + 1);

  const ssize_t sent = ::sendto(fd, bytes.data(), bytes.size(), 0,
                                reinterpret_cast<const struct sockaddr*>(&addr), addr_len);
  ::close(fd);
  ASSERT_EQ(sent, static_cast<ssize_t>(bytes.size()));
}

TEST(ProcessLock, IsExclusiveAndReusableAfterRelease) {
  ShortTempDir tmp("lck");
  const auto lock_path = tmp.path() / "ingress.lock";

  auto lock1 = ProcessLock::acquire(lock_path);
  ASSERT_TRUE(lock1.has_value());
  EXPECT_TRUE(lock1->held());

  auto lock2 = ProcessLock::acquire(lock_path);
  ASSERT_FALSE(lock2.has_value());
  EXPECT_EQ(lock2.error().kind, ErrorKind::kConflict);

  lock1->release();
  EXPECT_FALSE(lock1->held());

  auto lock3 = ProcessLock::acquire(lock_path);
  ASSERT_TRUE(lock3.has_value());
  EXPECT_TRUE(lock3->held());
}

TEST(Socket, RemovesStaleSocketOnlyWhenItIsASocket) {
  ShortTempDir tmp("cln");

  const auto missing = tmp.path() / "missing.sock";
  EXPECT_TRUE(cleanup_stale_socket(missing).has_value());

  const auto regular = tmp.path() / "regular.sock";
  {
    std::ofstream out(regular);
    out << "keep";
  }
  const auto regular_res = cleanup_stale_socket(regular);
  ASSERT_FALSE(regular_res.has_value());
  EXPECT_EQ(regular_res.error().kind, ErrorKind::kInvalid);
  EXPECT_TRUE(std::filesystem::exists(regular));

  const auto link = tmp.path() / "link.sock";
  std::filesystem::create_symlink(regular, link);
  const auto link_res = cleanup_stale_socket(link);
  ASSERT_FALSE(link_res.has_value());
  EXPECT_EQ(link_res.error().kind, ErrorKind::kInvalid);
  EXPECT_TRUE(std::filesystem::is_symlink(link));

  const auto dir = tmp.path() / "dir.sock";
  std::filesystem::create_directory(dir);
  const auto dir_res = cleanup_stale_socket(dir);
  ASSERT_FALSE(dir_res.has_value());
  EXPECT_EQ(dir_res.error().kind, ErrorKind::kInvalid);
  EXPECT_TRUE(std::filesystem::is_directory(dir));

  // Create a real stale socket without closing via DatagramSocket wrapper.
  const auto stale = tmp.path() / "stale.sock";
  const int fd = ::socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  ASSERT_GE(fd, 0);
  struct sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  const std::string stale_str = stale.string();
  std::memcpy(addr.sun_path, stale_str.data(), stale_str.size() + 1);
  ASSERT_EQ(
      ::bind(fd, reinterpret_cast<const struct sockaddr*>(&addr),
             static_cast<socklen_t>(offsetof(struct sockaddr_un, sun_path) + stale_str.size() + 1)),
      0);
  ::close(fd);
  ASSERT_TRUE(std::filesystem::exists(stale));

  EXPECT_TRUE(cleanup_stale_socket(stale).has_value());
  EXPECT_FALSE(std::filesystem::exists(stale));
}

TEST(Socket, BindsWithMode0666AndEnforces108ByteLimit) {
  ShortTempDir tmp("bnd");

  const std::filesystem::path too_long = "/" + std::string(kMaxUnixSocketPathLength - 1, 'a');
  const auto fail_res = DatagramSocket::bind(too_long);
  ASSERT_FALSE(fail_res.has_value());
  EXPECT_EQ(fail_res.error().kind, ErrorKind::kInvalid);

  const auto sock_path = tmp.path() / "access.sock";
  auto sock = DatagramSocket::bind(sock_path);
  ASSERT_TRUE(sock.has_value());

  struct stat st{};
  ASSERT_EQ(::lstat(sock_path.c_str(), &st), 0);
  EXPECT_TRUE(S_ISSOCK(st.st_mode));
  EXPECT_EQ(st.st_mode & 0777, 0666);

  sock->close();
  EXPECT_FALSE(std::filesystem::exists(sock_path));
}

TEST(Socket, ReportsTruncatedOverlongDatagram) {
  ShortTempDir tmp("trc");
  const auto sock_path = tmp.path() / "access.sock";
  auto sock = DatagramSocket::bind(sock_path);
  ASSERT_TRUE(sock.has_value());

  const std::vector<std::byte> payload(128, std::byte{0x42});
  send_datagram(sock_path, payload);

  std::vector<std::byte> small_buf(64);
  const RecvResult recv = sock->receive(small_buf);
  EXPECT_EQ(recv.status, RecvResult::Status::kTruncated);
}

std::size_t count_open_fds() {
  std::size_t count = 0;
  for (const auto& entry : std::filesystem::directory_iterator("/proc/self/fd")) {
    (void)entry;
    ++count;
  }
  return count;
}

TEST(Socket, DropsScmRightsDescriptorsWithoutLeaking) {
  ShortTempDir tmp("fds");
  const auto sock_path = tmp.path() / "access.sock";
  auto sock = DatagramSocket::bind(sock_path);
  ASSERT_TRUE(sock.has_value());

  const int sender_fd = ::socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  ASSERT_GE(sender_fd, 0);
  int pipe_fds[2] = {-1, -1};
  ASSERT_EQ(::pipe(pipe_fds), 0);

  struct sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  const std::string path_str = sock_path.string();
  std::memcpy(addr.sun_path, path_str.data(), path_str.size() + 1);
  const auto addr_len =
      static_cast<socklen_t>(offsetof(struct sockaddr_un, sun_path) + path_str.size() + 1);

  std::array<std::byte, 4> payload{std::byte{'R'}, std::byte{'G'}, std::byte{'W'}, std::byte{'A'}};
  struct iovec iov{};
  iov.iov_base = payload.data();
  iov.iov_len = payload.size();

  alignas(struct cmsghdr) std::array<std::byte, CMSG_SPACE(sizeof(int))> cmsg_buf{};
  struct msghdr msg{};
  msg.msg_name = &addr;
  msg.msg_namelen = addr_len;
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  msg.msg_control = cmsg_buf.data();
  msg.msg_controllen = cmsg_buf.size();

  struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
  ASSERT_NE(cmsg, nullptr);
  cmsg->cmsg_level = SOL_SOCKET;  // NOLINT(misc-include-cleaner)
  cmsg->cmsg_type = SCM_RIGHTS;
  cmsg->cmsg_len = CMSG_LEN(sizeof(int));
  std::memcpy(CMSG_DATA(cmsg), &pipe_fds[0], sizeof(int));

  const std::size_t fds_before = count_open_fds();
  std::array<std::byte, 64> recv_buf{};
  for (int i = 0; i < 100; ++i) {
    ASSERT_EQ(::sendmsg(sender_fd, &msg, 0), static_cast<ssize_t>(payload.size()));
    const RecvResult recv = sock->receive(recv_buf);
    EXPECT_EQ(recv.status, RecvResult::Status::kTruncated);
  }
  const std::size_t fds_after = count_open_fds();

  ::close(pipe_fds[0]);
  ::close(pipe_fds[1]);
  ::close(sender_fd);
  EXPECT_EQ(fds_after, fds_before);
}

}  // namespace
}  // namespace tiering::ingress
