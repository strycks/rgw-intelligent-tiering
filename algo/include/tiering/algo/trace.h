// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "tiering/error.h"

namespace tiering::algo {

inline constexpr std::string_view kTraceSchemaV2 = "rgw-tiering-algo/trace/v2";
inline constexpr std::int64_t kMaxTraceDays = 100000;

struct TraceMeta {
  std::string schema;
  std::string source;
  std::int64_t n_days = 0;
  std::int64_t n_objects = 0;
  std::string trace_sha256;
  std::optional<std::string> generator_config_sha256;
  std::optional<std::int64_t> seed;
};

struct TraceRow {
  std::string id;
  std::string label_class;
  std::vector<std::uint32_t> counts;  // size == meta.n_days
};

struct CountTrace {
  TraceMeta meta;
  std::vector<TraceRow> rows;  // in file order
};

// Matches ^[A-Za-z0-9._:/-]{1,256}$.
bool validate_object_id(std::string_view id) noexcept;

// Matches ^[a-z_]{1,32}$.
bool validate_label_class(std::string_view label_class) noexcept;

// Returns the lowercase hex SHA-256 digest of the given byte string.
Result<std::string> bytes_sha256(std::string_view data);

// Returns the lowercase hex SHA-256 digest of the file at path.
Result<std::string> file_sha256(const std::filesystem::path& path);

// Strictly parses and validates trace.meta.json using strict_json rules.
Result<TraceMeta> load_trace_meta(const std::filesystem::path& path);

// Loads and validates a .csv or .csv.gz count trace and its sibling trace.meta.json.
// When max_objects > 0, rejects traces with meta.n_objects > max_objects before hashing or
// allocating row storage. Error messages carry the Go reader's "line N: ..." prefixes.
Result<CountTrace> load_trace(const std::filesystem::path& trace_path,
                              std::int64_t max_objects = 0);

}  // namespace tiering::algo
