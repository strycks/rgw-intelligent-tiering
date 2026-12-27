// SPDX-License-Identifier: LGPL-2.1-or-later
#include <expected>
#include <iostream>
#include <span>

#include "cli.h"
#include "flags.h"
#include "tiering/algo/artifact.h"
#include "tiering/algo/fast.h"
#include "tiering/error.h"

namespace tiering::algo::cli {
Result<SweepData> compute_sweep(const Inputs& in, const OPTData& lower,
                                std::span<const double> grid, const Path& out) {
  auto result = fast::sweep(in.data, in.model, in.policy, 0, in.windows, grid, in.exp, &lower);
  if (!result) {
    return result;
  }
  result->schema = kSchemaSweepV3;
  result->category = {in.category.name, in.category.size_bytes};
  if (auto ok = write_artifact(out, *result); !ok) {
    return context("write " + out.string(), ok.error());
  }
  return result;
}

Result<void> sweep(int argc, char** argv) {
  tools::Flags flags{{"experiment", {"", "path to experiment.json"}},
                     {"category", {"", "size category name"}},
                     {"opt", {"", "path to opt.json"}},
                     {"out", {"", "output path for sweep.json"}},
                     {"trace", {"", "optional path to trace file override"}}};
  if (auto ok = tools::parse_flags_checked(argc, argv, flags); !ok) {
    return ok;
  }
  if (flags.at("experiment").value.empty() || flags.at("category").value.empty() ||
      flags.at("opt").value.empty() || flags.at("out").value.empty()) {
    return fail(ErrorKind::kInvalid,
                "all of --experiment, --category, --opt, and --out must be specified");
  }
  auto in = select(flags, "failed to ");
  if (!in) {
    return std::unexpected(in.error());
  }
  const auto& out = flags.at("out").value;
  auto lower = read_input<OPTData>(flags.at("opt").value, kSchemaOptV3, "opt.json", in->category);
  if (!lower) {
    return std::unexpected(lower.error());
  }
  if (auto ok = load_data(*in, "sweep"); !ok) {
    return ok;
  }
  auto grid = fast::build_theta_grid(in->exp.theta_grid, in->policy);
  if (!grid) {
    return context("build theta grid", grid.error());
  }
  auto result = compute_sweep(*in, *lower, *grid, out);
  if (!result) {
    return std::unexpected(result.error());
  }
  std::cerr << "sweep: evaluated " << result->alphas.size()
            << " alphas, top_k candidates=" << result->top_k.size() << "\n";
  return {};
}
}  // namespace tiering::algo::cli
