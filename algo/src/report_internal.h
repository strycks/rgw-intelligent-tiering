// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "tiering/algo/artifact.h"
#include "tiering/algo/config.h"
#include "tiering/error.h"
#include "tiering/policy.h"

namespace tiering::algo::report_detail {

// Reports whether path exists (following symlinks); only ENOENT counts as absent.
Result<bool> stat_optional(const std::filesystem::path& path);

// Serializes a Policy using Go-compatible indented JSON with a trailing newline.
Result<std::string> encode_policy_json(const Policy& policy);

struct CategoryArtifacts {
  SizeCategory cat;
  OPTData opt;
  SweepData sweep;
  FullData full;
  ProposalData proposal;
  std::optional<RecencyData> recency;
  std::string pol_bytes;
};

struct LoadedRunArtifacts {
  ManifestData manifest;
  TraceSummaryData trace_summary;
  PaybackData payback;
  std::vector<CategoryArtifacts> categories;
  std::size_t recency_count = 0;
};

// Reads and cross-checks all artifacts under run_dir without reading any external input files.
Result<LoadedRunArtifacts> load_and_validate_run(const std::filesystem::path& run_dir);

// Formats a double using Go's "%.6g", rendering NaN and infinity as "-".
std::string fmt_float_g6(double v);

}  // namespace tiering::algo::report_detail
