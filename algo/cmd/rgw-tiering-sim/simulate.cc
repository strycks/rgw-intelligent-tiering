// SPDX-License-Identifier: LGPL-2.1-or-later
#include <expected>
#include <iostream>

#include "cli.h"
#include "flags.h"
#include "tiering/algo/artifact.h"
#include "tiering/algo/fullsim.h"
#include "tiering/error.h"

namespace tiering::algo::cli {

Result<void> simulate(int argc, char** argv) {
  tools::Flags flags{{"experiment", {"", "path to experiment.json"}},
                     {"category", {"", "size category name"}},
                     {"sweep", {"", "path to sweep.json"}},
                     {"opt", {"", "path to opt.json"}},
                     {"out", {"", "output path for full.json"}},
                     {"trace", {"", "optional path to trace file override"}}};
  if (auto ok = tools::parse_flags_checked(argc, argv, flags); !ok) {
    return ok;
  }
  if (flags.at("experiment").value.empty() || flags.at("category").value.empty() ||
      flags.at("sweep").value.empty() || flags.at("opt").value.empty() ||
      flags.at("out").value.empty()) {
    return fail(ErrorKind::kInvalid,
                "all of --experiment, --category, --sweep, --opt, and --out must be specified");
  }
  auto in = select(flags, "failed to ");
  if (!in) {
    return std::unexpected(in.error());
  }
  const auto& out = flags.at("out").value;
  if (auto ok = load_data(*in, "simulate"); !ok) {
    return ok;
  }
  auto winners =
      read_input<SweepData>(flags.at("sweep").value, kSchemaSweepV3, "sweep.json", in->category);
  if (!winners) {
    return std::unexpected(winners.error());
  }
  auto lower = read_input<OPTData>(flags.at("opt").value, kSchemaOptV3, "opt.json", in->category);
  if (!lower) {
    return std::unexpected(lower.error());
  }
  // Aggregation already assigns the trace class to each object.
  auto full = execute_simulate(in->exp, in->data, in->model, in->policy, in->windows, *winners,
                               *lower, {}, in->category, out);
  if (!full) {
    return std::unexpected(full.error());
  }
  std::cerr << "simulate: completed " << full->candidates.size() << " candidates\n";
  return {};
}
}  // namespace tiering::algo::cli
