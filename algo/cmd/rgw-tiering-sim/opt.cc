// SPDX-License-Identifier: LGPL-2.1-or-later
#include <expected>
#include <format>
#include <iostream>

#include "cli.h"
#include "flags.h"
#include "tiering/algo/artifact.h"
#include "tiering/algo/viterbi.h"
#include "tiering/error.h"

namespace tiering::algo::cli {
Result<OPTData> compute_opt(const Inputs& in, const Path& out) {
  auto result = compute_opt_summary(in.data, in.model, in.tiers, 0, in.tiers.front(), in.windows);
  if (!result) {
    return result;
  }
  result->schema = kSchemaOptV3;
  result->category = {in.category.name, in.category.size_bytes};
  if (auto ok = write_artifact(out, *result); !ok) {
    return context("write opt summary", ok.error());
  }
  return result;
}

Result<void> opt(int argc, char** argv) {
  tools::Flags flags{{"experiment", {"", "path to experiment.json"}},
                     {"category", {"", "size category name"}},
                     {"out", {"", "output path for opt.json"}},
                     {"trace", {"", "optional path to trace file override"}}};
  if (auto ok = tools::parse_flags_checked(argc, argv, flags); !ok) {
    return ok;
  }
  if (flags.at("experiment").value.empty() || flags.at("category").value.empty() ||
      flags.at("out").value.empty()) {
    return fail(ErrorKind::kInvalid,
                "all of --experiment, --category, and --out must be specified");
  }
  auto in = select(flags, "failed to ");
  if (!in) {
    return std::unexpected(in.error());
  }
  const auto& out = flags.at("out").value;
  if (auto ok = load_data(*in, "opt"); !ok) {
    return ok;
  }
  auto result = compute_opt(*in, out);
  if (!result) {
    return std::unexpected(result.error());
  }
  std::cerr << std::format("opt: train_total={:.6g} test_total={:.6g} full_total={:.6g}\n",
                           result->train.total, result->test.total, result->full.total);
  return {};
}
}  // namespace tiering::algo::cli
