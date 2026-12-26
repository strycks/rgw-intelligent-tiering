// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/algo/aggregate.h"

#include <cstddef>
#include <cstdint>
#include <format>
#include <limits>
#include <utility>
#include <vector>

#include "tiering/algo/trace.h"
#include "tiering/error.h"

namespace tiering::algo {

Result<Dataset> build_dataset(const CountTrace& trace, std::int64_t size_bytes) {
  if (size_bytes < 1) {
    return fail(ErrorKind::kInvalid,
                std::format("field \"size_bytes\" must be >= 1, got {}", size_bytes));
  }
  if (trace.meta.n_days < 0) {
    return fail(ErrorKind::kInvalid,
                std::format("field \"n_days\" must be >= 0, got {}", trace.meta.n_days));
  }
  if (trace.rows.size() > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max())) {
    return fail(ErrorKind::kInvalid,
                std::format("object count {} exceeds int32 index limit", trace.rows.size()));
  }

  const std::int64_t n_days = trace.meta.n_days;
  std::vector<Object> objects;
  objects.reserve(trace.rows.size());

  for (std::size_t i = 0; i < trace.rows.size(); ++i) {
    const auto& row = trace.rows[i];
    std::vector<DayCount> accesses;
    for (std::size_t d = 0; d < row.counts.size(); ++d) {
      if (row.counts[d] > 0) {
        accesses.push_back(DayCount{.day = static_cast<std::int64_t>(d), .count = row.counts[d]});
      }
    }
    objects.push_back(Object{
        .id = row.id,
        .index = static_cast<std::int32_t>(i),
        .label_class = row.label_class,
        .create_day = 0,
        .end_day = n_days,
        .size = size_bytes,
        .accesses = std::move(accesses),
    });
  }

  return Dataset{
      .objects = std::move(objects),
      .config = DatasetConfig{.start_day = 0, .n_days = n_days},
      .meta = trace.meta,
  };
}

}  // namespace tiering::algo
