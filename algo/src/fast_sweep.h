// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once
#include <cstddef>
#include <functional>
#include <span>
#include <string_view>
#include <vector>

#include "tiering/algo/artifact.h"
#include "tiering/error.h"

namespace tiering::algo::fast::detail {
Result<void> compare_metrics(std::string_view window, const WindowMetrics& table,
                             const WindowMetrics& exact);
Result<std::vector<AlphaArtifact>> run_round(
    std::span<const double> alphas, std::size_t workers,
    const std::function<Result<AlphaArtifact>(double)>& run);
}  // namespace tiering::algo::fast::detail
