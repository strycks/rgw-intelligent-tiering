// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/algo/report.h"

#include <iostream>

#include "cli.h"
#include "flags.h"
#include "tiering/error.h"

namespace tiering::algo::cli {

Result<void> report(int argc, char** argv) {
  tools::Flags flags{{"run-dir", {"", "path to run output directory"}},
                     {"out", {"", "output path for report.md"}}};
  if (auto ok = tools::parse_flags_checked(argc, argv, flags); !ok) {
    return ok;
  }
  if (flags.at("run-dir").value.empty() || flags.at("out").value.empty()) {
    return fail(ErrorKind::kInvalid, "both --run-dir and --out must be specified");
  }
  const auto& out = flags.at("out").value;
  auto md = generate_markdown_report(flags.at("run-dir").value);
  if (!md) {
    return context("generate report", md.error());
  }
  if (auto ok = write_text(out, *md); !ok) {
    return context("write report", ok.error());
  }
  std::cerr << "report: wrote report to " << out << " (" << md->size() << " bytes)\n";
  return {};
}
}  // namespace tiering::algo::cli
