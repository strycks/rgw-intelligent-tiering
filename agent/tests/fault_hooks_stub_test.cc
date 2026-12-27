// SPDX-License-Identifier: LGPL-2.1-or-later
#include <gtest/gtest.h>
#include <stdlib.h>

#include <cstdlib>
#include <string>

#include "tiering/agent/fault_hooks.h"
#include "tiering/error.h"

namespace tiering::agent {
namespace {

class ScopedEnv {
 public:
  ScopedEnv(const char* name, const char* value) : name_(name) {
    const char* prev = std::getenv(name_);
    if (prev != nullptr) {
      had_prev_ = true;
      prev_ = prev;
    }
    if (value != nullptr) {
      ::setenv(name_, value, 1);
    } else {
      ::unsetenv(name_);
    }
  }

  ScopedEnv(const ScopedEnv&) = delete;
  ScopedEnv& operator=(const ScopedEnv&) = delete;
  ScopedEnv(ScopedEnv&&) = delete;
  ScopedEnv& operator=(ScopedEnv&&) = delete;

  ~ScopedEnv() {
    if (had_prev_) {
      ::setenv(name_, prev_.c_str(), 1);
    } else {
      ::unsetenv(name_);
    }
  }

 private:
  const char* name_;
  bool had_prev_ = false;
  std::string prev_;
};

TEST(FaultHooksBuild, RespectsCompileOption) {
  const ScopedEnv hook("RGW_TIERING_AGENT_TEST_HOOK", "invalid_point_syntax");
  const ScopedEnv filter("RGW_TIERING_AGENT_TEST_HOOK_KEY_HEX", nullptr);

  auto res = init_fault_hooks_from_env();
  if (fault_hooks_compiled()) {
    ASSERT_FALSE(res);
    EXPECT_EQ(res.error().kind, ErrorKind::kInvalid);
  } else {
    ASSERT_TRUE(res);
    EXPECT_EQ(*res, nullptr);
    const auto wh = fault_worker_hooks(*res);
    EXPECT_FALSE(static_cast<bool>(wh.after_claim));
    EXPECT_FALSE(static_cast<bool>(wh.after_commit));
    EXPECT_FALSE(static_cast<bool>(wh.after_counters));
  }
}

}  // namespace
}  // namespace tiering::agent
