// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "tiering/algo/aggregate.h"
#include "tiering/algo/artifact.h"
#include "tiering/algo/config.h"
#include "tiering/algo/cost.h"
#include "tiering/error.h"
#include "tiering/policy.h"

namespace tiering::algo {

// Generates payback/v2 rows across all size categories and downward tier pairs (a < b).
PaybackData generate_payback_data(const CostModel& cm, std::span<const std::string> tiers,
                                  std::span<const SizeCategory> categories);

// Computes dataset summary metrics and verifies count-sum invariants.
Result<TraceSummaryData> generate_trace_summary(const Dataset& ds, const Windows& windows);

struct ProposalResult {
  ProposalData data;
  std::optional<Policy> policy;
};

// Selects the best candidate from full simulation output, computes Pareto front and stability
// stats, and builds a validated proposed Policy when at least one candidate is feasible.
Result<ProposalResult> propose(const Experiment* exp, const FullData& full,
                               const Policy& base_policy);

// Writes proposal.json and conditionally proposed_policy.json atomically.
// Fails if status is not FEASIBLE and proposed_policy.json exists or cannot be stat'ed.
Result<void> write_proposal(const std::filesystem::path& out_dir, const ProposalData& prop_data,
                            const Policy* prop_policy);

// Constructs a manifest/v4 artifact with build-time git/compiler metadata and input SHA-256 hashes.
Result<ManifestData> generate_manifest(std::string_view run_id,
                                       const std::filesystem::path& exp_path, const Experiment& exp,
                                       const CostModel& cm, const Policy& base_policy,
                                       const std::filesystem::path& trace_meta_path);

// Reads all artifacts from run_dir, cross-checks them fail-closed, and renders report.md.
// Only run_dir is read; no referenced input paths are opened.
Result<std::string> generate_markdown_report(const std::filesystem::path& run_dir);

}  // namespace tiering::algo
