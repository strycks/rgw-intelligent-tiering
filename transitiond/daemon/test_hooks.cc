// SPDX-License-Identifier: LGPL-2.1-or-later

#include "test_hooks.h"

#ifdef TRANSITIOND_TEST_HOOKS

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>

namespace rgw::tier::transition {

TestHooks TestHooks::from_env() {
  TestHooks hooks;
  const char* env_probe = std::getenv("RGW_TIER_TRANSITIOND_TEST_NULL_RAW_HEAD_PROBE");
  if (env_probe && std::strcmp(env_probe, "1") == 0) {
    hooks.probe_enabled_ = true;
    std::cerr << "rgw-tier-transitiond: null raw head probe enabled "
                 "[RGW_TIER_TRANSITIOND_TEST_HOOKS_BUILD]\n";
  }

  const char* env_dir = std::getenv("RGW_TIER_TRANSITIOND_TEST_PAUSE_DIR");
  if (!env_dir || *env_dir == '\0') {
    return hooks;
  }

  std::string dir(env_dir);
  if (dir.empty() || dir[0] != '/') {
    std::cerr << "rgw-tier-transitiond: test hook pause dir invalid; hooks disabled\n";
    return hooks;
  }

  struct stat st;
  if (stat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
    std::cerr << "rgw-tier-transitiond: test hook pause dir invalid; hooks disabled\n";
    return hooks;
  }

  hooks.pause_dir_ = dir;

  // Emit banner containing RGW_TIER_TRANSITIOND_TEST_HOOKS_BUILD marker so it is present in binary
  // symbols/text.
  std::cerr << "rgw-tier-transitiond: test hooks enabled [RGW_TIER_TRANSITIOND_TEST_HOOKS_BUILD], "
               "pause dir="
            << hooks.pause_dir_ << "\n";
  return hooks;
}

void TestHooks::pause_point(const char* name) const {
  if (!enabled()) {
    return;
  }

  std::string arm = pause_dir_ + "/" + name + ".arm";
  std::string reached = pause_dir_ + "/" + name + ".reached";
  std::string release = pause_dir_ + "/" + name + ".release";

  // Atomic unlink ensures that exactly one request consumes one arm signal.
  if (unlink(arm.c_str()) != 0) {
    return;
  }

  // Ensure no stale release marker exists from a prior operation before publishing reached
  unlink(release.c_str());
  unlink(reached.c_str());

  int fd = open(reached.c_str(), O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0644);
  if (fd >= 0) {
    close(fd);
  }

  constexpr auto kMaxWait = std::chrono::seconds(120);
  constexpr auto kPollInterval = std::chrono::milliseconds(10);
  const auto start = std::chrono::steady_clock::now();

  while (std::chrono::steady_clock::now() - start < kMaxWait) {
    if (access(release.c_str(), F_OK) == 0) {
      unlink(release.c_str());
      unlink(reached.c_str());
      return;
    }
    std::this_thread::sleep_for(kPollInterval);
  }

  std::cerr << "rgw-tier-transitiond: test hook release timeout for " << name << '\n';
  unlink(reached.c_str());
}

}  // namespace rgw::tier::transition

#endif  // TRANSITIOND_TEST_HOOKS
