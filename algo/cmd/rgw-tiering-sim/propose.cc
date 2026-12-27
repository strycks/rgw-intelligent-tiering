// SPDX-License-Identifier: LGPL-2.1-or-later
#include <expected>
#include <iostream>

#include "cli.h"
#include "flags.h"
#include "tiering/algo/artifact.h"
#include "tiering/algo/report.h"
#include "tiering/error.h"

namespace tiering::algo::cli {

Result<void> propose_policy(int argc, char** argv) {
  tools::Flags flags{{"experiment", {"", "path to experiment.json"}},
                     {"category", {"", "size category name"}},
                     {"full", {"", "path to full.json"}},
                     {"out-dir", {"", "output directory for proposal artifacts"}}};
  if (auto ok = tools::parse_flags_checked(argc, argv, flags); !ok) {
    return ok;
  }
  if (flags.at("experiment").value.empty() || flags.at("category").value.empty() ||
      flags.at("full").value.empty() || flags.at("out-dir").value.empty()) {
    return fail(ErrorKind::kInvalid,
                "all of --experiment, --category, --full, and --out-dir must be specified");
  }
  auto in = select(flags, "");
  if (!in) {
    return std::unexpected(in.error());
  }
  const auto& out = flags.at("out-dir").value;
  auto policy = load_base(in->exp.resolved_base_policy);
  if (!policy) {
    return context("load base policy", policy.error());
  }
  auto full = read_input<FullData>(flags.at("full").value, kSchemaFullV3, "full.json", in->category,
                                   "read ");
  if (!full) {
    return std::unexpected(full.error());
  }
  auto result = propose(&in->exp, *full, *policy);
  if (!result) {
    return std::unexpected(result.error());
  }
  const auto& proposed = result->policy;
  if (auto ok = write_proposal(out, result->data, proposed ? &*proposed : nullptr); !ok) {
    return context("write proposal", ok.error());
  }
  std::cerr << "propose: status=" << result->data.status
            << " chosen_id=" << result->data.chosen_id.value_or("none")
            << " pareto=" << result->data.pareto.size() << "\n";
  return {};
}
}  // namespace tiering::algo::cli
