// SPDX-License-Identifier: LGPL-2.1-or-later
#include "ramp.h"

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <random>
#include <string>
#include <system_error>

#include "flags.h"
#include "tiering/clock.h"
#include "tiering/socket_transition_client.h"

namespace {
tiering::tools::Duration jitter(tiering::tools::Duration base) {
  thread_local std::mt19937 generator{std::random_device{}()};
  double factor = 0.75 + std::uniform_int_distribution<int>(0, 49)(generator) / 100.0;
  return std::chrono::duration_cast<tiering::tools::Duration>(base * factor);
}
}  // namespace

int main(int argc, char** argv) {
  using namespace tiering;
  using namespace tiering::tools;
  using namespace std::chrono_literals;
  Flags flags{{"input", {"", "Path to JSON Lines input file"}},
              {"concurrency", {"2", "Number of concurrent worker goroutines", "int"}},
              {"discover-first",
               {"", "Execute DISCOVER first and send observed mtime as expected_mtime_ns", ""}},
              {"summary-json", {"", "Optional path to export summary metrics as JSON"}}};
  Duration timeout = 5min;
  if (auto status = parse_flags(argc, argv, flags, timeout)) {
    return *status;
  }
  const auto& input = flags.at("input").value;
  const auto& output = flags.at("summary-json").value;
  bool discover = flags.at("discover-first").value == "true";
  const auto& value = flags.at("concurrency").value;
  long count = std::strtol(value.c_str(), nullptr, 0);
  if (input.empty()) {
    std::cerr << "Error: --input is required\n";
    return 1;
  }
  if (auto valid = validate_flags(count, timeout); !valid) {
    std::cerr << "Error: " << valid.error().message << "\n";
    return 2;
  }
  auto concurrency = static_cast<int>(count);
  std::ifstream file(input);
  if (!file) {
    std::cerr << "Error opening input file: open " << input << ": "
              << std::generic_category().message(errno) << "\n";
    return 1;
  }
  auto items = load_items(file);
  if (!items) {
    std::cerr << "Error: " << items.error().message << "\n";
    return 2;
  }
  std::cout << "Loaded " << items->size() << " items. Running ramp with concurrency=" << concurrency
            << ", discover_first=" << std::boolalpha << discover << "\n"
            << std::flush;
  SystemClock clock;
  SocketTransitionClient client(flags.at("socket").value, clock);
  Runner runner{client, clock, timeout, discover, jitter};
  auto start = clock.steady_now();
  auto results = runner.run(concurrency, *items);
  if (!results) {
    std::cerr << "Error: " << results.error().message << "\n";
    return 2;
  }
  auto summary = aggregate(*results, clock.steady_now() - start);
  summary.print(std::cout);
  if (!output.empty()) {
    auto json = summary.json();
    if (!json) {
      std::cerr << "Error writing summary JSON to " << output << ": " << json.error().message
                << "\n";
      return 1;
    }
    errno = 0;
    std::ofstream stream(output);
    int error_code = 0;
    if (!stream) {
      error_code = errno;
    } else {
      stream << *json;
      if (!stream) {
        error_code = errno;
      }
      stream.close();
      if (!stream && error_code == 0) {
        error_code = errno;
      }
    }
    if (!stream) {
      std::cerr << "Error writing summary JSON to " << output << ": "
                << std::generic_category().message(error_code) << "\n";
      return 1;
    }
    std::cout << "Wrote summary JSON to " << output << "\n";
  }
}
