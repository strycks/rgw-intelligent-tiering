// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/agent/fault_hooks.h"

#include <gtest/gtest.h>
#include <stdlib.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "fault_hooks_impl.h"
#include "tiering/clock.h"
#include "tiering/error.h"

namespace tiering::agent {
namespace {

using namespace std::chrono_literals;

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

ParsedHook require_hook(const Result<std::optional<ParsedHook>>& res) {
  EXPECT_TRUE(res.has_value());
  if (!res.has_value()) {
    return {};
  }
  const auto& opt = *res;
  EXPECT_TRUE(opt.has_value());
  return opt.value_or(ParsedHook{});
}

std::string require_filter(const Result<std::optional<std::string>>& res) {
  EXPECT_TRUE(res.has_value());
  if (!res.has_value()) {
    return {};
  }
  const auto& opt = *res;
  EXPECT_TRUE(opt.has_value());
  return opt.value_or(std::string{});
}

TEST(FaultHooks, ParsesValidAndInvalidSpecs) {
  const auto p1 = require_hook(parse_hook_spec("after_cas_commit:exit"));
  EXPECT_EQ(p1.point, HookPoint::kAfterCasCommit);
  EXPECT_EQ(p1.action, HookAction::kExit);
  EXPECT_TRUE(p1.arg.empty());

  const auto p2 = require_hook(parse_hook_spec("after_cas1:exit"));
  EXPECT_EQ(p2.point, HookPoint::kAfterCas1);
  EXPECT_EQ(p2.action, HookAction::kExit);

  const auto p3 = require_hook(parse_hook_spec("after_cas1:pause:/tmp/test_file"));
  EXPECT_EQ(p3.point, HookPoint::kAfterCas1);
  EXPECT_EQ(p3.action, HookAction::kPause);
  EXPECT_EQ(p3.arg, "/tmp/test_file");

  auto p_empty = parse_hook_spec("   ");
  ASSERT_TRUE(p_empty);
  EXPECT_FALSE(p_empty->has_value());

  const std::string_view invalid[] = {
      "bad_point:exit",
      "after_cas1:unknown",
      "after_cas1:pause",
      "after_cas1:pause:",
      "after_cas1:pause:   ",
      "after_cas1:pause:/a:/b",
      "after_cas_commit:exit:extra",
      "incomplete",
  };
  for (const auto spec : invalid) {
    const auto res = parse_hook_spec(spec);
    ASSERT_FALSE(res) << "expected error for: " << spec;
    EXPECT_EQ(res.error().kind, ErrorKind::kInvalid);
  }
}

TEST(FaultHooks, ParsesGcAfterCountersPoint) {
  const auto p1 = require_hook(parse_hook_spec("gc_after_counters:exit"));
  EXPECT_EQ(p1.point, HookPoint::kGcAfterCounters);
  EXPECT_EQ(p1.action, HookAction::kExit);
  EXPECT_TRUE(p1.arg.empty());

  const auto p2 = require_hook(parse_hook_spec("gc_after_counters:pause:/x"));
  EXPECT_EQ(p2.point, HookPoint::kGcAfterCounters);
  EXPECT_EQ(p2.action, HookAction::kPause);
  EXPECT_EQ(p2.arg, "/x");

  const auto bad = parse_hook_spec("gc_after_counter:exit");
  ASSERT_FALSE(bad);
  EXPECT_EQ(bad.error().kind, ErrorKind::kInvalid);
}

TEST(FaultHooks, KeyFilterAndSingleTrigger) {
  auto k_empty = parse_key_filter_hex("");
  ASSERT_TRUE(k_empty);
  EXPECT_FALSE(k_empty->has_value());

  EXPECT_EQ(require_filter(parse_key_filter_hex("6b31")), "k1");
  EXPECT_EQ(require_filter(parse_key_filter_hex("6B31")), "k1");

  EXPECT_FALSE(parse_key_filter_hex("6b3"));
  EXPECT_FALSE(parse_key_filter_hex("zz"));

  auto err_no_hook = FaultHooks::create("", "6b31");
  ASSERT_FALSE(err_no_hook);
  EXPECT_EQ(err_no_hook.error().kind, ErrorKind::kInvalid);

  auto err_wrong_point = FaultHooks::create("after_cas1:exit", "6b31");
  ASSERT_FALSE(err_wrong_point);
  EXPECT_EQ(err_wrong_point.error().kind, ErrorKind::kInvalid);

  std::vector<std::pair<std::string, std::string>> writes;
  std::vector<int> exits;
  FaultHookOps ops;
  ops.write_file = [&](const std::string& path, std::string_view data) {
    writes.emplace_back(path, std::string(data));
  };
  ops.file_exists = [](const std::string&) { return false; };
  ops.exit = [&](int code) { exits.push_back(code); };
  ops.sleep = [](std::chrono::milliseconds) {};
  ops.now = []() { return SteadyTime{}; };

  auto hooks = FaultHooks::create("gc_after_counters:pause:/tmp/p", "6b31", ops);
  ASSERT_TRUE(hooks && *hooks);

  auto wh = fault_worker_hooks(*hooks);
  wh.after_counters("k2");
  EXPECT_TRUE(writes.empty());

  // Unmatched point does not consume the single trigger.
  wh.after_claim();
  wh.after_commit();
  EXPECT_TRUE(writes.empty());

  wh.after_counters("k1");
  ASSERT_EQ(writes.size(), 1U);
  EXPECT_EQ(writes[0].first, "/tmp/p.reached");
  EXPECT_EQ(writes[0].second, "reached\n");

  // Second match does not trigger again.
  wh.after_counters("k1");
  EXPECT_EQ(writes.size(), 1U);
  EXPECT_TRUE(exits.empty());
}

TEST(FaultHooks, RejectsWhitespaceInKeyFilter) {
  const std::string_view bad[] = {" ", "\t\n", " 6b31", "6b31 ", "6b 31", "\n6b31"};
  for (const auto s : bad) {
    const auto res = parse_key_filter_hex(s);
    ASSERT_FALSE(res) << "expected error for: [" << s << "]";
    EXPECT_EQ(res.error().kind, ErrorKind::kInvalid);
  }
  for (const auto f : {" ", "\t\n"}) {
    const auto created = FaultHooks::create("gc_after_counters:pause:/tmp/p", f);
    ASSERT_FALSE(created);
    EXPECT_EQ(created.error().kind, ErrorKind::kInvalid);
  }
}

TEST(FaultHooks, ExitActionAndPauseTimeoutExitCodes) {
  std::vector<int> exits;
  FaultHookOps exit_ops;
  exit_ops.exit = [&](int code) { exits.push_back(code); };

  auto exit_hook = FaultHooks::create("after_cas1:exit", "", exit_ops);
  ASSERT_TRUE(exit_hook && *exit_hook);
  auto wh_exit = fault_worker_hooks(*exit_hook);
  wh_exit.after_claim();
  wh_exit.after_claim();
  ASSERT_EQ(exits.size(), 1U);
  EXPECT_EQ(exits[0], 86);

  exits.clear();
  SteadyTime fake_now{};
  int sleeps = 0;
  FaultHookOps pause_ops;
  pause_ops.write_file = [](const std::string&, std::string_view) {};
  pause_ops.file_exists = [](const std::string&) { return true; };
  pause_ops.exit = [&](int code) { exits.push_back(code); };
  pause_ops.now = [&]() { return fake_now; };
  pause_ops.sleep = [&](std::chrono::milliseconds d) {
    ++sleeps;
    fake_now += d;
  };

  auto pause_hook = FaultHooks::create("after_cas_commit:pause:/tmp/hold", "", pause_ops);
  ASSERT_TRUE(pause_hook && *pause_hook);
  auto wh_pause = fault_worker_hooks(*pause_hook);
  wh_pause.after_commit();
  ASSERT_EQ(exits.size(), 1U);
  EXPECT_EQ(exits[0], 87);
  EXPECT_EQ(sleeps, 1201);
}

TEST(FaultHooks, PauseResumesWhenFileDisappears) {
  SteadyTime fake_now{};
  int checks = 0;
  int sleeps = 0;
  std::vector<int> exits;
  FaultHookOps ops;
  ops.write_file = [](const std::string&, std::string_view) {};
  ops.file_exists = [&](const std::string&) { return ++checks < 3; };
  ops.exit = [&](int code) { exits.push_back(code); };
  ops.now = [&]() { return fake_now; };
  ops.sleep = [&](std::chrono::milliseconds d) {
    ++sleeps;
    fake_now += d;
  };

  auto hook = FaultHooks::create("after_cas1:pause:/tmp/p", "", ops);
  ASSERT_TRUE(hook && *hook);
  (*hook)->trigger(HookPoint::kAfterCas1);
  EXPECT_EQ(checks, 3);
  EXPECT_EQ(sleeps, 2);
  EXPECT_TRUE(exits.empty());
}

TEST(FaultHooks, TriggersOnceAcrossThreads) {
  std::atomic<int> exits{0};
  FaultHookOps ops;
  ops.exit = [&](int code) {
    EXPECT_EQ(code, 86);
    exits.fetch_add(1, std::memory_order_relaxed);
  };

  auto hook = FaultHooks::create("after_cas_commit:exit", "", ops);
  ASSERT_TRUE(hook && *hook);

  std::vector<std::jthread> threads;
  threads.reserve(8);
  for (int i = 0; i < 8; ++i) {
    threads.emplace_back([&]() {
      for (int j = 0; j < 100; ++j) {
        (*hook)->trigger(HookPoint::kAfterCasCommit);
      }
    });
  }
  threads.clear();
  EXPECT_EQ(exits.load(), 1);
}

TEST(FaultHooks, InitFromEnvReadsConfiguredVariables) {
  {
    const ScopedEnv hook("RGW_TIERING_AGENT_TEST_HOOK", nullptr);
    const ScopedEnv filter("RGW_TIERING_AGENT_TEST_HOOK_KEY_HEX", nullptr);
    auto res = init_fault_hooks_from_env();
    ASSERT_TRUE(res);
    EXPECT_EQ(*res, nullptr);
  }
  {
    const ScopedEnv hook("RGW_TIERING_AGENT_TEST_HOOK", "bad_point:exit");
    const ScopedEnv filter("RGW_TIERING_AGENT_TEST_HOOK_KEY_HEX", nullptr);
    auto res = init_fault_hooks_from_env();
    ASSERT_FALSE(res);
    EXPECT_EQ(res.error().kind, ErrorKind::kInvalid);
  }
  {
    const ScopedEnv hook("RGW_TIERING_AGENT_TEST_HOOK", "gc_after_counters:exit");
    const ScopedEnv filter("RGW_TIERING_AGENT_TEST_HOOK_KEY_HEX", "6b31");
    auto res = init_fault_hooks_from_env();
    ASSERT_TRUE(res && *res);
    EXPECT_EQ((*res)->point(), HookPoint::kGcAfterCounters);
    EXPECT_EQ((*res)->action(), HookAction::kExit);
  }
}

}  // namespace
}  // namespace tiering::agent
