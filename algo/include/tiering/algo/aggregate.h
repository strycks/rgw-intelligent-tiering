// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "tiering/algo/trace.h"
#include "tiering/error.h"

namespace tiering::algo {

struct DayCount {
  std::int64_t day = 0;
  std::uint32_t count = 0;

  bool operator==(const DayCount&) const = default;
};

struct Object {
  std::string id;
  std::int32_t index = 0;
  std::string label_class;
  std::int64_t create_day = 0;
  std::int64_t end_day = 0;  // exclusive; equals meta.n_days
  std::int64_t size = 0;
  std::vector<DayCount> accesses;
};

struct DatasetConfig {
  std::int64_t start_day = 0;
  std::int64_t n_days = 0;

  bool operator==(const DatasetConfig&) const = default;
};

struct Dataset {
  std::vector<Object> objects;
  DatasetConfig config;
  TraceMeta meta;
};

// Aggregates a CountTrace into a Dataset with fixed object size_bytes >= 1.
Result<Dataset> build_dataset(const CountTrace& trace, std::int64_t size_bytes);

}  // namespace tiering::algo
