// SPDX-License-Identifier: LGPL-2.1-or-later
#include <cstddef>
#include <exception>
#include <format>
#include <iostream>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "commands.h"
#include "flags.h"
#include "tiering/agent/fault_hooks.h"
#include "tiering/identity.h"

namespace tiering::agent::cli {
namespace {
int usage(std::string_view message) {
  std::cerr << message << '\n';
  return 2;
}

int digit(unsigned char c) {
  if (c >= '0' && c <= '9') {
    return c - '0';
  }
  if (c >= 'a' && c <= 'f') {
    return c - 'a' + 10;
  }
  if (c >= 'A' && c <= 'F') {
    return c - 'A' + 10;
  }
  return -1;
}

int parse_object(const tools::Flags& flags, ObjectId& object) {
  object.bucket = {flags.at("tenant").value, flags.at("bucket-instance").value};
  const auto& hex = flags.at("key-hex").value;
  if (object.bucket.instance.empty() || hex.empty()) {
    return usage("--bucket-instance and --key-hex flags are required");
  }
  int high = 0;
  for (std::size_t i = 0; i < hex.size(); ++i) {
    auto byte = static_cast<unsigned char>(hex[i]);
    int n = digit(byte);
    if (n < 0) {
      auto msg = std::format("invalid key-hex: encoding/hex: invalid byte: U+{:04X}", byte);
      if ((byte >= 32 && byte <= 126) || (byte >= 161 && byte != 173)) {
        msg += std::format(" '{}'", static_cast<char>(byte < 128 ? byte : 0xc0 | (byte >> 6)));
        if (byte >= 128) {
          msg.insert(msg.size() - 1, 1, static_cast<char>(0x80 | (byte & 63)));
        }
      }
      return usage(msg);
    }
    if (i % 2 == 0) {
      high = n * 16;
    } else {
      object.storage_key.push_back(static_cast<char>(high + n));
    }
  }
  if (hex.size() % 2 != 0) {
    return usage("invalid key-hex: encoding/hex: odd length hex string");
  }
  return 0;
}
}  // namespace

int dispatch(int argc, char** argv) {
  auto hooks = init_fault_hooks_from_env();
  if (!hooks) {
    return usage("Error initializing test hook: " + hooks.error().message);
  }
  if (argc < 2) {
    return usage("Usage: rgw-tiering-agent <subcommand> --config <path> [flags]");
  }
  std::string name = argv[1];
  if (name == "-h" || name == "--help" || name == "help") {
    std::cerr << "Usage: rgw-tiering-agent <run|once|eval|inspect|reconcile|mode> --config <path> "
                 "[flags]\n";
    return 0;
  }
  const std::map<std::string, Command> commands{{"run", Command::Run},
                                                {"once", Command::Once},
                                                {"eval", Command::Eval},
                                                {"inspect", Command::Inspect},
                                                {"reconcile", Command::Reconcile}};
  Options options{Command::Run};
  options.hooks = fault_worker_hooks(*hooks);
  if (name == "mode") {
    if (argc < 3) {
      return usage("Usage: rgw-tiering-agent mode <get|set> --config <path> [--day-seconds N]");
    }
    std::string_view action = argv[2];
    if (action != "get" && action != "set") {
      return usage("unknown mode action: " + std::string(action));
    }
    options.command = action == "set" ? Command::Set : Command::Get;
    name += " " + std::string(action);
    ++argv;
    --argc;
  } else if (commands.contains(name)) {
    options.command = commands.at(name);
  } else {
    return usage("Unknown subcommand: " + name);
  }
  const auto cmd = options.command;
  tools::Flags flags{{"config", {"", "path to config JSON"}}};
  if (cmd == Command::Set) {
    flags["day-seconds"] = {"", "day seconds value (1..86400)", "int"};
  }
  if (cmd == Command::Once) {
    flags["day"] = {"-1", "filter OID day", "int"};
    flags["include-open-day"] = {"", "include open day in scan", ""};
  }
  if (cmd == Command::Reconcile) {
    flags["dry-run"] = {"", "dry run without inserting hints", ""};
  }
  if (cmd == Command::Eval || cmd == Command::Inspect) {
    flags["tenant"] = {"", "bucket tenant"};
    flags["bucket-instance"] = {"", "bucket instance"};
    flags["key-hex"] = {"", "key hex"};
  }
  std::vector<char*> args(argv + 1, argv + argc);
  args.front() = name.data();
  if (!tools::parse_flags_checked(argc - 1, args.data(), flags)) {
    return 2;
  }
  if (cmd == Command::Set) {
    options.day = flags.at("day-seconds").integer;
    if (!options.day || *options.day < 1 || *options.day > 86400) {
      return usage("--day-seconds must be between 1 and 86400");
    }
  }
  if (cmd == Command::Once) {
    options.day = flags.at("day").integer;
    options.include_open = flags.at("include-open-day").value == "true";
  }
  if (cmd == Command::Reconcile) {
    options.dry = flags.at("dry-run").value == "true";
  }
  if ((cmd == Command::Eval || cmd == Command::Inspect) &&
      parse_object(flags, options.object) != 0) {
    return 2;
  }
  const auto& path = flags.at("config").value;
  if (path.empty()) {
    return usage("--config flag is required");
  }
  return start(options, path);
}
}  // namespace tiering::agent::cli

int main(int argc, char** argv) {
  try {
    return tiering::agent::cli::dispatch(argc, argv);
  } catch (const std::exception& e) {
    return tiering::agent::cli::failure("run", e.what());
  }
}
