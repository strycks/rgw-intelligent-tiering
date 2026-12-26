// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <gtest/gtest.h>

#include <bit>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

#include "tiering/algo/cost.h"
#include "tiering/policy.h"

namespace tiering::algo::fullsim_test {

inline std::filesystem::path example_path(std::string_view name) {
  return std::filesystem::path(TIERING_ALGO_EXAMPLE_DIR) / name;
}

inline std::filesystem::path fixture_path(std::string_view name) {
  return std::filesystem::path(TIERING_ALGO_FIXTURE_DIR) / name;
}

inline std::uint64_t double_bits(double v) noexcept { return std::bit_cast<std::uint64_t>(v); }

template <typename T>
inline const T& require_opt(const std::optional<T>& opt, const char* what) {
  if (!opt.has_value()) {
    throw std::logic_error(what);
  }
  return *opt;
}

inline double parse_hex_double(const std::string& token) {
  char* end = nullptr;
  const double value = std::strtod(token.c_str(), &end);
  EXPECT_NE(end, token.c_str()) << "failed to parse hex double: " << token;
  EXPECT_EQ(*end, '\0') << "trailing chars in hex double: " << token;
  return value;
}

inline CostModel load_aws_cost() {
  const auto res = load_cost_model(example_path("cost.aws-us-east-1.json"));
  EXPECT_TRUE(res.has_value()) << (res ? "" : res.error().message);
  return *res;
}

inline Policy make_base_policy() {
  return Policy{
      .ewma_alpha = 0.5,
      .tiers =
          {
              Tier{.storage_class = "STANDARD", .also_matches = {}, .min_score = 1.0},
              Tier{.storage_class = "COLD", .also_matches = {}, .min_score = 0.25},
              Tier{.storage_class = "GLACIER", .also_matches = {}, .min_score = 0.0},
          },
      .min_object_size_bytes = 0,
      .defer_days = 1,
      .max_eval_horizon_days = 365,
  };
}

}  // namespace tiering::algo::fullsim_test
