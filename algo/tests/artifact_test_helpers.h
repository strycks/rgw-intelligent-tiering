// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstddef>
#include <functional>
#include <nlohmann/json.hpp>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "temp_dir.h"
#include "tiering/algo/artifact.h"
#include "tiering/file_io.h"

namespace tiering::algo::artifact_test {

inline std::string fixture_path(std::string_view name) {
  return std::string(TIERING_ALGO_FIXTURE_DIR) + "/" + std::string(name);
}

inline std::string read_fixture(std::string_view name) {
  const auto res = read_file(fixture_path(name));
  EXPECT_TRUE(res.has_value()) << name << ": " << res.error().message;
  return res.value_or("");
}

struct FieldCase {
  std::string path;          // Dot/bracket path for navigating the JSON tree.
  std::string display_path;  // Error-message path (uses map[key] format for map entries).
  bool is_map_entry = false;
  bool nullable = false;
  nlohmann::json::value_t type = nlohmann::json::value_t::null;
};

// Recursively collects every object field in a JSON document, recording array element [0] and
// map entry keys so mutation tests are generated directly from the golden files.
inline void collect_fields(const nlohmann::json& node, const std::string& prefix,
                           const std::string& display_prefix,
                           const std::set<std::string, std::less<>>& nullable_paths,
                           const std::set<std::string, std::less<>>& map_paths,
                           std::vector<FieldCase>& out) {
  if (!node.is_object()) {
    return;
  }
  const bool parent_is_map = map_paths.contains(prefix);
  for (const auto& [k, v] : node.items()) {
    std::string p = prefix;
    if (!p.empty()) {
      p.push_back('.');
    }
    p.append(k);
    std::string dp = display_prefix;
    if (parent_is_map) {
      dp.push_back('[');
      dp.append(k);
      dp.push_back(']');
    } else {
      if (!dp.empty()) {
        dp.push_back('.');
      }
      dp.append(k);
    }
    out.push_back(FieldCase{
        .path = p,
        .display_path = dp,
        .is_map_entry = parent_is_map,
        .nullable = nullable_paths.contains(dp),
        .type = v.type(),
    });
    if (v.is_object()) {
      collect_fields(v, p, dp, nullable_paths, map_paths, out);
    } else if (v.is_array() && !v.empty() && v[0].is_object()) {
      collect_fields(v[0], p + "[0]", dp + "[0]", nullable_paths, map_paths, out);
    }
  }
}

inline nlohmann::json* navigate_parent(nlohmann::json& root, const std::string& path,
                                       std::string& leaf_key) {
  nlohmann::json* cur = &root;
  std::size_t pos = 0;
  while (pos < path.size()) {
    const std::size_t dot = path.find('.', pos);
    const std::size_t len = (dot == std::string::npos) ? path.size() - pos : dot - pos;
    const std::string part = path.substr(pos, len);
    if (dot == std::string::npos) {
      leaf_key = part;
      return cur;
    }
    const std::size_t bracket = part.find('[');
    if (bracket != std::string::npos) {
      const std::string key = part.substr(0, bracket);
      const std::string idx_str = part.substr(bracket + 1, part.size() - bracket - 2);
      const auto idx = static_cast<std::size_t>(std::stoul(idx_str));
      cur = &((*cur)[key][idx]);
    } else {
      cur = &((*cur)[part]);
    }
    pos = dot + 1;
  }
  return nullptr;
}

inline nlohmann::json wrong_value_for(nlohmann::json::value_t type) {
  if (type == nlohmann::json::value_t::string) {
    return 123;
  }
  if (type == nlohmann::json::value_t::array) {
    return "not-an-array";
  }
  if (type == nlohmann::json::value_t::object) {
    return "not-an-object";
  }
  return "not-a-matching-type";
}

inline void expect_error_names_path(std::string_view message, const std::string& display_path,
                                    std::string_view golden_name) {
  using ::testing::HasSubstr;
  if (message.find(display_path) != std::string_view::npos) {
    return;
  }
  // FullData validation annotates candidates[0] with "(<id>)" matching Go.
  constexpr std::string_view kCandPrefix = "candidates[0].";
  if (display_path.starts_with(kCandPrefix)) {
    const std::string suffix = display_path.substr(kCandPrefix.size() - 1);
    EXPECT_THAT(message, HasSubstr("candidates[0](")) << golden_name;
    EXPECT_THAT(message, HasSubstr(suffix)) << golden_name;
    return;
  }
  EXPECT_THAT(message, HasSubstr(display_path)) << golden_name;
}

template <typename T>
void check_generated_field_mutations(std::string_view golden_name, std::string_view schema,
                                     const std::set<std::string, std::less<>>& nullable_paths,
                                     const std::set<std::string, std::less<>>& map_paths = {}) {
  using ::testing::HasSubstr;
  const std::string text = read_fixture(golden_name);
  ASSERT_TRUE(parse_artifact<T>(text, schema).has_value());
  const nlohmann::json root = nlohmann::json::parse(text);
  std::vector<FieldCase> fields;
  collect_fields(root, "", "", nullable_paths, map_paths, fields);
  ASSERT_FALSE(fields.empty());

  for (const auto& fc : fields) {
    if (!fc.is_map_entry) {
      nlohmann::json mut = root;
      std::string leaf;
      nlohmann::json* parent = navigate_parent(mut, fc.path, leaf);
      ASSERT_NE(parent, nullptr) << fc.path;
      parent->erase(leaf);
      const auto res = parse_artifact<T>(mut.dump(), schema);
      EXPECT_FALSE(res.has_value()) << golden_name << " missing " << fc.display_path;
      if (!res) {
        expect_error_names_path(res.error().message, fc.display_path, golden_name);
      }
    }
    {
      nlohmann::json mut = root;
      std::string leaf;
      nlohmann::json* parent = navigate_parent(mut, fc.path, leaf);
      ASSERT_NE(parent, nullptr) << fc.path;
      (*parent)[leaf] = nullptr;
      const auto res = parse_artifact<T>(mut.dump(), schema);
      if (fc.nullable) {
        EXPECT_TRUE(res.has_value()) << golden_name << " null " << fc.display_path << ": "
                                     << (res ? "" : res.error().message);
      } else {
        EXPECT_FALSE(res.has_value()) << golden_name << " non-null " << fc.display_path;
        if (!res) {
          expect_error_names_path(res.error().message, fc.display_path, golden_name);
        }
      }
    }
    if (fc.type != nlohmann::json::value_t::null) {
      nlohmann::json mut = root;
      std::string leaf;
      nlohmann::json* parent = navigate_parent(mut, fc.path, leaf);
      ASSERT_NE(parent, nullptr) << fc.path;
      (*parent)[leaf] = wrong_value_for(fc.type);
      const auto res = parse_artifact<T>(mut.dump(), schema);
      EXPECT_FALSE(res.has_value()) << golden_name << " wrong type " << fc.display_path;
      if (!res) {
        expect_error_names_path(res.error().message, fc.display_path, golden_name);
      }
    }
    if (!fc.is_map_entry) {
      nlohmann::json mut = root;
      std::string leaf;
      nlohmann::json* parent = navigate_parent(mut, fc.path, leaf);
      ASSERT_NE(parent, nullptr) << fc.path;
      (*parent)["extra_unknown_neighbor"] = 1;
      const auto res = parse_artifact<T>(mut.dump(), schema);
      EXPECT_FALSE(res.has_value()) << golden_name << " unknown neighbor of " << fc.display_path;
      if (!res) {
        EXPECT_THAT(res.error().message, HasSubstr("extra_unknown_neighbor")) << golden_name;
      }
    }
  }
}

template <typename T>
void check_golden_round_trip(std::string_view name, std::string_view schema) {
  const std::string expected = read_fixture(name);
  ASSERT_FALSE(expected.empty());
  const auto parsed = parse_artifact<T>(expected, schema);
  ASSERT_TRUE(parsed.has_value()) << name << ": " << parsed.error().message;
  const auto reencoded = encode_artifact(*parsed);
  ASSERT_TRUE(reencoded.has_value()) << name << ": " << reencoded.error().message;
  EXPECT_EQ(*reencoded, expected) << name;

  TempDir tmp("artifact_rt");
  const auto out = tmp.path() / "out.json";
  ASSERT_TRUE(write_artifact(out, *parsed).has_value());
  const auto on_disk = read_file(out);
  ASSERT_TRUE(on_disk.has_value());
  EXPECT_EQ(*on_disk, expected) << name;
  const auto reread = read_artifact<T>(out, schema);
  ASSERT_TRUE(reread.has_value()) << name << ": " << reread.error().message;
  EXPECT_EQ(*reread, *parsed) << name;
}

}  // namespace tiering::algo::artifact_test
