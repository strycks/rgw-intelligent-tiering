// SPDX-License-Identifier: LGPL-2.1-or-later
#include <algorithm>
#include <iostream>
#include <string>
#include <string_view>
#include <utility>

#include "artifact_codec.h"
#include "cli.h"
#include "flags.h"
#include "tiering/algo/gen.h"
#include "tiering/error.h"

namespace {

void print_usage() {
  std::cerr
      << "Usage: rgw-tiering-sim <subcommand> [flags]\n"
      << "Subcommands:\n"
      << "  gen      --config <synthetic.json> --out-dir <dir>\n"
      << "  opt      --experiment <exp.json> --category <name> --out <opt.json> [--trace <trace>]\n"
      << "  sweep    --experiment <exp.json> --category <name> --opt <opt.json> --out <sweep.json> "
         "[--trace <trace>]\n"
      << "  simulate --experiment <exp.json> --category <name> --sweep <sweep.json> --opt "
         "<opt.json> --out <full.json> [--trace <trace>]\n"
      << "  propose  --experiment <exp.json> --category <name> --full <full.json> --out-dir <dir>\n"
      << "  recency  --experiment <exp.json> --category <name> --opt <opt.json> --out "
         "<recency.json> [--trace <trace>] [--idle-days 30,90] [--min-size-bytes 131072]\n"
      << "  report   --run-dir <dir> --out <report.md>\n"
      << "  run      --experiment <exp.json> --out-dir <dir> [--run-id <id>] [--recency-idle-days "
         "30,90] [--recency-min-size-bytes 131072]\n";
}

std::string flatten(std::string s) {
  std::replace(s.begin(), s.end(), '\n', ' ');
  return s;
}

tiering::Result<void> handle_gen(int argc, char** argv) {
  tiering::tools::Flags flags{
      {"config", {"", "path to synthetic trace config JSON"}},
      {"out-dir", {"", "output directory for generated trace files"}},
  };
  if (auto parsed = tiering::tools::parse_flags_checked(argc - 1, argv + 1, flags); !parsed) {
    return parsed;
  }

  const std::string& config_path = flags.at("config").value;
  const std::string& out_dir = flags.at("out-dir").value;
  if (config_path.empty() || out_dir.empty()) {
    return tiering::fail(tiering::ErrorKind::kInvalid,
                         "both --config and --out-dir must be specified");
  }

  auto loaded = tiering::algo::load_generator_config(config_path);
  if (!loaded) {
    return tiering::fail(loaded.error().kind,
                         "failed to load gen config: " + loaded.error().message,
                         loaded.error().code);
  }

  if (auto ok = tiering::algo::artifact_detail::mkdir_all(out_dir); !ok) {
    return tiering::fail(tiering::ErrorKind::kInvalid,
                         "failed to create out-dir " + out_dir + ": " + ok.error().message,
                         ok.error().code);
  }

  auto meta = tiering::algo::generate_trace(loaded->config, loaded->sha256, out_dir);
  if (!meta) {
    return tiering::fail(meta.error().kind, "gen: generate trace: " + meta.error().message,
                         meta.error().code);
  }

  std::cerr << "gen: created " << loaded->config.n_objects << " objects across " << meta->n_days
            << " days\n";
  return {};
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    print_usage();
    return 1;
  }
  const std::string_view cmd(argv[1]);
  tiering::Result<void> res;
  if (cmd == "gen") {
    res = handle_gen(argc, argv);
  } else if (cmd == "opt") {
    res = tiering::algo::cli::opt(argc - 1, argv + 1);
  } else if (cmd == "sweep") {
    res = tiering::algo::cli::sweep(argc - 1, argv + 1);
  } else if (cmd == "simulate") {
    res = tiering::algo::cli::simulate(argc - 1, argv + 1);
  } else if (cmd == "propose") {
    res = tiering::algo::cli::propose_policy(argc - 1, argv + 1);
  } else if (cmd == "recency") {
    res = tiering::algo::cli::recency(argc - 1, argv + 1);
  } else if (cmd == "run") {
    res = tiering::algo::cli::run(argc - 1, argv + 1);
  } else if (cmd == "report") {
    res = tiering::algo::cli::report(argc - 1, argv + 1);
  } else {
    std::cerr << "unknown subcommand " << tiering::algo::cli::quote(std::string(cmd)) << "\n";
    print_usage();
    return 1;
  }

  if (!res) {
    std::string msg = res.error().message;
    const std::string prefix = std::string(cmd) + ":";
    const std::string prefix2 = std::string(cmd) + " [";
    if (msg.rfind(prefix, 0) != 0 && msg.rfind(prefix2, 0) != 0) {
      msg = std::string(cmd) + ": " + msg;
    }
    std::cerr << "error: " << flatten(std::move(msg)) << "\n";
    return 1;
  }
  return 0;
}
