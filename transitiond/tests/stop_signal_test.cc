// SPDX-License-Identifier: LGPL-2.1-or-later

#include "daemon/stop_signal.h"

#include <gtest/gtest.h>

#include <chrono>
#include <thread>

namespace rgw::tier::transition {

TEST(StopSignal, StopSignalInterruptsLongWait) {
  StopSignal sig;
  bool wait_result = false;
  auto start = std::chrono::steady_clock::now();

  std::jthread t([&]() { wait_result = sig.wait_for(std::chrono::hours(1)); });

  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  sig.request_stop();
  t.join();

  auto elapsed = std::chrono::steady_clock::now() - start;
  ASSERT_TRUE(wait_result);
  ASSERT_TRUE(elapsed < std::chrono::seconds(1));
  ASSERT_TRUE(sig.stop_requested());
}

TEST(StopSignal, StopSignalPreRequested) {
  StopSignal sig;
  sig.request_stop();

  auto start = std::chrono::steady_clock::now();
  bool wait_result = sig.wait_for(std::chrono::hours(1));
  auto elapsed = std::chrono::steady_clock::now() - start;

  ASSERT_TRUE(wait_result);
  ASSERT_TRUE(elapsed < std::chrono::milliseconds(100));
}

TEST(StopSignal, StopSignalTimeoutWithoutStop) {
  StopSignal sig;
  auto start = std::chrono::steady_clock::now();
  bool wait_result = sig.wait_for(std::chrono::milliseconds(20));
  auto elapsed = std::chrono::steady_clock::now() - start;

  ASSERT_TRUE(!wait_result);
  ASSERT_TRUE(elapsed >= std::chrono::milliseconds(18));
  ASSERT_TRUE(!sig.stop_requested());
}

}  // namespace rgw::tier::transition
