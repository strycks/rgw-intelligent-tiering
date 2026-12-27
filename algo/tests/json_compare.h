// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <gtest/gtest.h>
#include <zlib.h>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

#include "tiering/algo/artifact.h"

namespace tiering::algo::test_util {

inline std::string gunzip_bytes(const std::filesystem::path& path) {
  std::unique_ptr<gzFile_s, decltype(&::gzclose)> gz(::gzopen(path.c_str(), "rb"), &::gzclose);
  EXPECT_NE(gz, nullptr) << path;
  if (!gz) {
    return {};
  }
  std::string out;
  char buf[4096];
  for (;;) {
    const int n = ::gzread(gz.get(), buf, sizeof(buf));
    if (n < 0) {
      int errnum = 0;
      ADD_FAILURE() << path << ": gzread failed: " << ::gzerror(gz.get(), &errnum);
      return {};
    }
    if (n == 0) {
      break;
    }
    out.append(buf, static_cast<std::size_t>(n));
  }
  const int close_rc = ::gzclose(gz.release());
  EXPECT_EQ(close_rc, Z_OK) << path << ": gzclose failed";
  if (close_rc != Z_OK) {
    return {};
  }
  return out;
}

inline void expect_json_near(const nlohmann::ordered_json& actual,
                             const nlohmann::ordered_json& expected, double rel_tol,
                             const std::string& path = "$") {
  ASSERT_EQ(actual.type(), expected.type()) << path << ": type mismatch";
  if (expected.is_object()) {
    ASSERT_EQ(actual.size(), expected.size()) << path << ": object size mismatch";

    const bool is_candidate = expected.contains("id") && expected.contains("alpha") &&
                              expected.contains("theta") &&
                              expected.contains("min_object_size_bytes");
    const bool has_theta_star = expected.contains("theta_star_id") && expected.contains("kept");

    auto ait = actual.begin();
    auto eit = expected.begin();
    for (; eit != expected.end(); ++ait, ++eit) {
      ASSERT_EQ(ait.key(), eit.key()) << path << ": key order mismatch";
      if ((is_candidate && eit.key() == "id") || (has_theta_star && eit.key() == "theta_star_id")) {
        continue;
      }
      expect_json_near(ait.value(), eit.value(), rel_tol, path + "." + eit.key());
    }

    if (is_candidate) {
      const auto theta = actual.at("theta").get<std::vector<double>>();
      const std::string want_id =
          format_candidate_id(actual.at("alpha").get<double>(), theta,
                              actual.at("min_object_size_bytes").get<std::int64_t>());
      EXPECT_EQ(actual.at("id").get<std::string>(), want_id) << path << ".id";
    }
    if (has_theta_star) {
      const auto& e_kept = expected.at("kept");
      const auto& a_kept = actual.at("kept");
      ASSERT_TRUE(e_kept.is_array() && a_kept.is_array()) << path << ".kept: expected array";
      ASSERT_EQ(a_kept.size(), e_kept.size()) << path << ".kept: array size mismatch";
      const std::string& e_star = expected.at("theta_star_id").get_ref<const std::string&>();
      bool found = false;
      for (std::size_t i = 0; i < e_kept.size(); ++i) {
        if (e_kept[i].at("id").get_ref<const std::string&>() == e_star) {
          EXPECT_EQ(actual.at("theta_star_id").get<std::string>(),
                    a_kept[i].at("id").get<std::string>())
              << path << ".theta_star_id";
          found = true;
          break;
        }
      }
      EXPECT_TRUE(found) << path << ".theta_star_id not found in expected kept";
    }
    return;
  }
  if (expected.is_array()) {
    ASSERT_EQ(actual.size(), expected.size()) << path << ": array size mismatch";
    for (std::size_t i = 0; i < expected.size(); ++i) {
      expect_json_near(actual[i], expected[i], rel_tol, path + "[" + std::to_string(i) + "]");
    }
    return;
  }
  if (expected.is_number_float()) {
    const double a = actual.get<double>();
    const double e = expected.get<double>();
    EXPECT_LE(std::fabs(a - e), rel_tol * std::fabs(e))
        << path << ": actual=" << a << " expected=" << e << " rel_tol=" << rel_tol;
    return;
  }
  EXPECT_EQ(actual, expected) << path;
}

inline void expect_json_gz_near(const std::string& actual_bytes,
                                const std::filesystem::path& expected_gz_path, double rel_tol) {
  const std::string expected_bytes = gunzip_bytes(expected_gz_path);
  ASSERT_FALSE(expected_bytes.empty()) << "failed to read golden gzip JSON: " << expected_gz_path;
  expect_json_near(nlohmann::ordered_json::parse(actual_bytes),
                   nlohmann::ordered_json::parse(expected_bytes), rel_tol);
}

}  // namespace tiering::algo::test_util
