// SPDX-License-Identifier: LGPL-2.1-or-later
#include <algorithm>
#include <cstddef>
#include <expected>
#include <iostream>
#include <string>
#include <string_view>
#include <utility>

#include "tiering/algo/gen.h"
#include "tiering/error.h"

namespace {

void print_usage() {
  std::cerr << "Usage: rgw-tiering-sim <subcommand> [flags]\n"
            << "Subcommands:\n"
            << "  gen      --config <synthetic.json> --out-dir <dir>\n";
}

void print_gen_usage() {
  std::cerr << "Usage of gen:\n"
            << "  -config string\n"
            << "    \tpath to synthetic trace config JSON\n"
            << "  -out-dir string\n"
            << "    \toutput directory for generated trace files\n";
}

std::string flatten(std::string s) {
  std::replace(s.begin(), s.end(), '\n', ' ');
  return s;
}

tiering::Result<void> handle_gen(int argc, char** argv) {
  std::string config_path;
  std::string out_dir;

  for (int i = 2; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    // Follow Go's flag.FlagSet.parseOne order: stop at non-flag or "--", strip one or two
    // dashes, validate syntax, split at '=', then match help or defined flags.
    if (arg.size() < 2 || arg[0] != '-') {
      break;
    }
    std::size_t num_minuses = 1;
    if (arg[1] == '-') {
      num_minuses = 2;
      if (arg.size() == 2) {
        break;
      }
    }
    std::string_view name = arg.substr(num_minuses);
    if (name.empty() || name[0] == '-' || name[0] == '=') {
      const std::string msg = "bad flag syntax: " + std::string(arg);
      std::cerr << msg << "\n";
      print_gen_usage();
      return tiering::fail(tiering::ErrorKind::kInvalid, msg);
    }

    bool has_value = false;
    std::string_view value;
    const std::size_t eq = name.find('=');
    if (eq != std::string_view::npos) {
      value = name.substr(eq + 1);
      has_value = true;
      name = name.substr(0, eq);
    }

    if (name == "h" || name == "help") {
      print_gen_usage();
      return tiering::fail(tiering::ErrorKind::kInvalid, "flag: help requested");
    }

    std::string* target = nullptr;
    if (name == "config") {
      target = &config_path;
    } else if (name == "out-dir") {
      target = &out_dir;
    } else {
      const std::string msg = "flag provided but not defined: -" + std::string(name);
      std::cerr << msg << "\n";
      print_gen_usage();
      return tiering::fail(tiering::ErrorKind::kInvalid, msg);
    }

    if (has_value) {
      *target = std::string(value);
    } else if (i + 1 < argc) {
      *target = argv[++i];
    } else {
      const std::string msg = "flag needs an argument: -" + std::string(name);
      std::cerr << msg << "\n";
      print_gen_usage();
      return tiering::fail(tiering::ErrorKind::kInvalid, msg);
    }
  }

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
