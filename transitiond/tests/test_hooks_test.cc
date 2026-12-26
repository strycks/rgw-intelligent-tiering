// SPDX-License-Identifier: LGPL-2.1-or-later

#include "daemon/test_hooks.h"

#include <fcntl.h>
#include <gtest/gtest.h>
#include <stdlib.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <string>
#include <thread>

namespace rgw::tier::transition {

TEST(TestHooks, TestHooksFlow) {
  char temp_template[] = "/tmp/test_hooks_dir_XXXXXX";
  char* temp_dir = mkdtemp(temp_template);
  ASSERT_TRUE(temp_dir != nullptr);
  std::string dir(temp_dir);

  setenv("RGW_TIER_TRANSITIOND_TEST_PAUSE_DIR", dir.c_str(), 1);
  auto hooks = TestHooks::from_env();
  ASSERT_TRUE(hooks.enabled());

  // 1. No arm file: after_native_transition returns immediately (< 100 ms)
  auto start = std::chrono::steady_clock::now();
  hooks.after_native_transition();
  auto elapsed = std::chrono::steady_clock::now() - start;
  ASSERT_TRUE(elapsed < std::chrono::milliseconds(100));

  // 2. Armed: thread pauses until release
  std::string arm = dir + "/post_transition.arm";
  std::string reached = dir + "/post_transition.reached";
  std::string release = dir + "/post_transition.release";

  int arm_fd = open(arm.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0644);
  ASSERT_TRUE(arm_fd >= 0);
  close(arm_fd);

  std::atomic<bool> thread_done{false};
  std::jthread t([&]() {
    hooks.after_native_transition();
    thread_done = true;
  });

  // Wait for reached file to appear
  start = std::chrono::steady_clock::now();
  while (access(reached.c_str(), F_OK) != 0) {
    ASSERT_TRUE(std::chrono::steady_clock::now() - start < std::chrono::seconds(2));
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }

  // Verify thread is still blocked after 100 ms
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  ASSERT_TRUE(!thread_done);

  // Create release file
  int rel_fd = open(release.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0644);
  ASSERT_TRUE(rel_fd >= 0);
  close(rel_fd);

  t.join();
  ASSERT_TRUE(thread_done.load());

  // arm, reached, release must all be deleted
  ASSERT_TRUE(access(arm.c_str(), F_OK) != 0);
  ASSERT_TRUE(access(reached.c_str(), F_OK) != 0);
  ASSERT_TRUE(access(release.c_str(), F_OK) != 0);

  // 3. Two threads call concurrently with only one arm: exactly one thread pauses
  arm_fd = open(arm.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0644);
  ASSERT_TRUE(arm_fd >= 0);
  close(arm_fd);

  std::atomic<bool> t1_done{false};
  std::atomic<bool> t2_done{false};

  std::jthread th1([&]() {
    hooks.after_native_transition();
    t1_done = true;
  });
  std::jthread th2([&]() {
    hooks.after_native_transition();
    t2_done = true;
  });

  // One thread must finish immediately (< 200 ms) while the other blocks
  start = std::chrono::steady_clock::now();
  while (!t1_done && !t2_done) {
    ASSERT_TRUE(std::chrono::steady_clock::now() - start < std::chrono::seconds(2));
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  ASSERT_TRUE(t1_done ^ t2_done);

  // Release the paused one
  rel_fd = open(release.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0644);
  ASSERT_TRUE(rel_fd >= 0);
  close(rel_fd);

  th1.join();
  th2.join();
  ASSERT_TRUE(t1_done && t2_done);

  rmdir(dir.c_str());
}

TEST(TestHooks, TestHooksRelativePathDisabled) {
  setenv("RGW_TIER_TRANSITIOND_TEST_PAUSE_DIR", "relative/path", 1);
  auto hooks = TestHooks::from_env();
  ASSERT_TRUE(!hooks.enabled());

  auto start = std::chrono::steady_clock::now();
  hooks.after_native_transition();
  auto elapsed = std::chrono::steady_clock::now() - start;
  ASSERT_TRUE(elapsed < std::chrono::milliseconds(50));
}

TEST(TestHooks, NamedPausePointsIndependent) {
  char temp_template[] = "/tmp/test_hooks_named_XXXXXX";
  char* temp_dir = mkdtemp(temp_template);
  ASSERT_TRUE(temp_dir != nullptr);
  std::string dir(temp_dir);

  setenv("RGW_TIER_TRANSITIOND_TEST_PAUSE_DIR", dir.c_str(), 1);
  auto hooks = TestHooks::from_env();
  ASSERT_TRUE(hooks.enabled());

  // Arm only discover
  std::string discover_arm = dir + "/discover.arm";
  std::string discover_reached = dir + "/discover.reached";
  std::string discover_release = dir + "/discover.release";
  int arm_fd = open(discover_arm.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0644);
  ASSERT_TRUE(arm_fd >= 0);
  close(arm_fd);

  // Calling precheck_after_index_read must return immediately (not blocked by discover.arm)
  auto start = std::chrono::steady_clock::now();
  hooks.precheck_after_index_read();
  auto elapsed = std::chrono::steady_clock::now() - start;
  ASSERT_TRUE(elapsed < std::chrono::milliseconds(100));

  // Calling discover_after_index_read must pause
  std::atomic<bool> discover_done{false};
  std::jthread t([&]() {
    hooks.discover_after_index_read();
    discover_done = true;
  });

  start = std::chrono::steady_clock::now();
  while (access(discover_reached.c_str(), F_OK) != 0) {
    ASSERT_TRUE(std::chrono::steady_clock::now() - start < std::chrono::seconds(2));
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  ASSERT_FALSE(discover_done.load());

  // Release discover
  int rel_fd = open(discover_release.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0644);
  ASSERT_TRUE(rel_fd >= 0);
  close(rel_fd);

  t.join();
  ASSERT_TRUE(discover_done.load());

  rmdir(dir.c_str());
}

TEST(TestHooks, NullRawHeadProbeEnv) {
  unsetenv("RGW_TIER_TRANSITIOND_TEST_NULL_RAW_HEAD_PROBE");
  auto hooks = TestHooks::from_env();
  ASSERT_FALSE(hooks.null_raw_head_probe_enabled());

  setenv("RGW_TIER_TRANSITIOND_TEST_NULL_RAW_HEAD_PROBE", "0", 1);
  hooks = TestHooks::from_env();
  ASSERT_FALSE(hooks.null_raw_head_probe_enabled());

  setenv("RGW_TIER_TRANSITIOND_TEST_NULL_RAW_HEAD_PROBE", "true", 1);
  hooks = TestHooks::from_env();
  ASSERT_FALSE(hooks.null_raw_head_probe_enabled());

  setenv("RGW_TIER_TRANSITIOND_TEST_NULL_RAW_HEAD_PROBE", "1", 1);
  hooks = TestHooks::from_env();
  ASSERT_TRUE(hooks.null_raw_head_probe_enabled());

  unsetenv("RGW_TIER_TRANSITIOND_TEST_NULL_RAW_HEAD_PROBE");
  hooks = TestHooks::from_env();
  ASSERT_FALSE(hooks.null_raw_head_probe_enabled());
}

TEST(TestHooks, PretransitionHookIndependent) {
  char temp_template[] = "/tmp/test_hooks_pretrans_XXXXXX";
  char* temp_dir = mkdtemp(temp_template);
  ASSERT_TRUE(temp_dir != nullptr);
  std::string dir(temp_dir);

  setenv("RGW_TIER_TRANSITIOND_TEST_PAUSE_DIR", dir.c_str(), 1);
  auto hooks = TestHooks::from_env();
  ASSERT_TRUE(hooks.enabled());

  // Arm only pretransition
  std::string pretrans_arm = dir + "/pretransition.arm";
  std::string pretrans_reached = dir + "/pretransition.reached";
  std::string pretrans_release = dir + "/pretransition.release";
  int arm_fd = open(pretrans_arm.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0644);
  ASSERT_TRUE(arm_fd >= 0);
  close(arm_fd);

  // Calling other hooks must return immediately (< 100 ms)
  auto start = std::chrono::steady_clock::now();
  hooks.after_get_bucket();
  hooks.discover_after_index_read();
  hooks.precheck_after_index_read();
  hooks.after_native_transition();
  auto elapsed = std::chrono::steady_clock::now() - start;
  ASSERT_TRUE(elapsed < std::chrono::milliseconds(100));

  // Calling before_native_transition must pause
  std::atomic<bool> pretrans_done{false};
  std::jthread t([&]() {
    hooks.before_native_transition();
    pretrans_done = true;
  });

  start = std::chrono::steady_clock::now();
  while (access(pretrans_reached.c_str(), F_OK) != 0) {
    ASSERT_TRUE(std::chrono::steady_clock::now() - start < std::chrono::seconds(2));
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  ASSERT_FALSE(pretrans_done.load());

  // Release pretransition
  int rel_fd = open(pretrans_release.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0644);
  ASSERT_TRUE(rel_fd >= 0);
  close(rel_fd);

  t.join();
  ASSERT_TRUE(pretrans_done.load());

  rmdir(dir.c_str());
}

TEST(TestHooks, PausesAfterTransitionAndBucketLoad) {
  char temp_template[] = "/tmp/test_hooks_pause_XXXXXX";
  char* temp_dir = mkdtemp(temp_template);
  ASSERT_TRUE(temp_dir != nullptr);
  std::string dir(temp_dir);

  setenv("RGW_TIER_TRANSITIOND_TEST_PAUSE_DIR", dir.c_str(), 1);
  auto hooks = TestHooks::from_env();
  ASSERT_TRUE(hooks.enabled());

  // 1. post_transition hook: not armed -> returns immediately (< 100 ms)
  auto start = std::chrono::steady_clock::now();
  hooks.after_native_transition();
  auto elapsed = std::chrono::steady_clock::now() - start;
  ASSERT_TRUE(elapsed < std::chrono::milliseconds(100));

  // post_transition hook: armed -> creates .reached, waits for .release
  std::string pt_arm = dir + "/post_transition.arm";
  std::string pt_reached = dir + "/post_transition.reached";
  std::string pt_release = dir + "/post_transition.release";
  int arm_fd = open(pt_arm.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0644);
  ASSERT_TRUE(arm_fd >= 0);
  close(arm_fd);

  std::atomic<bool> pt_done{false};
  std::jthread t1([&]() {
    hooks.after_native_transition();
    pt_done = true;
  });

  start = std::chrono::steady_clock::now();
  while (access(pt_reached.c_str(), F_OK) != 0) {
    ASSERT_TRUE(std::chrono::steady_clock::now() - start < std::chrono::seconds(2));
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  ASSERT_FALSE(pt_done.load());

  int rel_fd = open(pt_release.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0644);
  ASSERT_TRUE(rel_fd >= 0);
  close(rel_fd);
  t1.join();
  ASSERT_TRUE(pt_done.load());

  ASSERT_TRUE(access(pt_arm.c_str(), F_OK) != 0);
  ASSERT_TRUE(access(pt_reached.c_str(), F_OK) != 0);
  ASSERT_TRUE(access(pt_release.c_str(), F_OK) != 0);

  // 2. after_get_bucket hook: not armed -> returns immediately (< 100 ms)
  start = std::chrono::steady_clock::now();
  hooks.after_get_bucket();
  elapsed = std::chrono::steady_clock::now() - start;
  ASSERT_TRUE(elapsed < std::chrono::milliseconds(100));

  // after_get_bucket hook: armed -> creates .reached, waits for .release
  std::string agb_arm = dir + "/after_get_bucket.arm";
  std::string agb_reached = dir + "/after_get_bucket.reached";
  std::string agb_release = dir + "/after_get_bucket.release";
  arm_fd = open(agb_arm.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0644);
  ASSERT_TRUE(arm_fd >= 0);
  close(arm_fd);

  std::atomic<bool> agb_done{false};
  std::jthread t2([&]() {
    hooks.after_get_bucket();
    agb_done = true;
  });

  start = std::chrono::steady_clock::now();
  while (access(agb_reached.c_str(), F_OK) != 0) {
    ASSERT_TRUE(std::chrono::steady_clock::now() - start < std::chrono::seconds(2));
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  ASSERT_FALSE(agb_done.load());

  rel_fd = open(agb_release.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0644);
  ASSERT_TRUE(rel_fd >= 0);
  close(rel_fd);
  t2.join();
  ASSERT_TRUE(agb_done.load());

  ASSERT_TRUE(access(agb_arm.c_str(), F_OK) != 0);
  ASSERT_TRUE(access(agb_reached.c_str(), F_OK) != 0);
  ASSERT_TRUE(access(agb_release.c_str(), F_OK) != 0);

  rmdir(dir.c_str());
}

}  // namespace rgw::tier::transition
