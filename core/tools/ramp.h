// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <istream>
#include <map>
#include <optional>
#include <ostream>
#include <string>
#include <utility>
#include <vector>

#include "tiering/clock.h"
#include "tiering/error.h"
#include "tiering/transition.h"

namespace tiering::tools {
using Duration = std::chrono::nanoseconds;
using Items = std::vector<TransitionRequest>;
Result<Items> load_items(std::istream& input, std::size_t limit = 1 << 20);
Result<void> validate_flags(long concurrency, Duration timeout);

struct ItemResult {
  std::string final;
  int discovers = 0;
  int discover_errors = 0;
  int transition_errors = 0;
  std::vector<std::pair<TransitionOutcome, Duration>> replies;
  Duration latency{};
  std::uint64_t bytes = 0;
};

struct Runner {
  TransitionClient& client;
  Clock& clock;
  Duration timeout;
  bool discover_first;
  std::function<Duration(Duration)> jitter;
  ItemResult process(int worker, TransitionRequest request) const;
  Result<std::vector<ItemResult>> run(int concurrency, const Items& items) const;
};

struct Summary {
  std::size_t total = 0;
  std::map<std::string, int> finals;
  int discovers = 0;
  int transitions = 0;
  std::map<std::string, int> outcomes;
  int discover_errors = 0;
  int transition_errors = 0;
  std::uint64_t bytes = 0;
  double completed_rate = 0;
  double finished_rate = 0;
  double attempt_rate = 0;
  double mib_rate = 0;
  Duration elapsed{};

  struct Percentiles {
    std::optional<std::int64_t> p50, p95, p99;
  };

  Percentiles attempts, items, completed;
  Result<std::string> json() const;
  void print(std::ostream& out) const;
};

Summary aggregate(const std::vector<ItemResult>& results, Duration elapsed);
}  // namespace tiering::tools
