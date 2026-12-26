// SPDX-License-Identifier: LGPL-2.1-or-later
#include <algorithm>
#include <iostream>
#include <string>
#include <string_view>
#include <utility>

#include "flags.h"
#include "tiering/algo/gen.h"
#include "tiering/error.h"

namespace {

void print_usage() {
  std::cerr << "Usage: rgw-tiering-sim <subcommand> [flags]\n"
            << "Subcommands:\n"
            << "  gen      --config <synthetic.json> --out-dir <dir>\n";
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
  } else {
    std::cerr << "unknown subcommand \"" << cmd << "\"\n";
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
