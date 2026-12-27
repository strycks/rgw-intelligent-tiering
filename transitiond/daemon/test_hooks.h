// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <string>

namespace rgw::tier::transition {

// Read once before starting workers so every request uses the same pause directory.
class TestHooks {
 public:
#ifdef TRANSITIOND_TEST_HOOKS
  static TestHooks from_env();

  bool enabled() const noexcept { return !pause_dir_.empty(); }

  bool null_raw_head_probe_enabled() const noexcept { return probe_enabled_; }
#else
  static TestHooks from_env() { return {}; }

  bool enabled() const noexcept { return false; }

  bool null_raw_head_probe_enabled() const noexcept { return false; }
#endif

  void after_get_bucket() const { pause_point("after_get_bucket"); }

  void discover_after_index_read() const { pause_point("discover"); }

  void precheck_after_index_read() const { pause_point("precheck"); }

  void before_native_transition() const { pause_point("pretransition"); }

  void after_native_transition() const { pause_point("post_transition"); }

 private:
#ifdef TRANSITIOND_TEST_HOOKS
  void pause_point(const char* name) const;
  std::string pause_dir_;
  bool probe_enabled_ = false;
#else
  void pause_point(const char*) const {}
#endif
};

}  // namespace rgw::tier::transition
