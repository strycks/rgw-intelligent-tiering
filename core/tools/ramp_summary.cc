// SPDX-License-Identifier: LGPL-2.1-or-later
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <format>
#include <map>
#include <optional>
#include <ostream>
#include <string>
#include <utility>
#include <vector>

#include "flags.h"
#include "ramp.h"
#include "tiering/error.h"
#include "tiering/go_json.h"
#include "tiering/transition_protocol.h"

namespace tiering::tools {
namespace {
using namespace std::chrono;
constexpr double kMiB = 1024 * 1024;

Summary::Percentiles percentiles(std::vector<Duration>& samples) {
  if (samples.empty()) {
    return {};
  }
  std::ranges::sort(samples);
  auto rank = [&](std::size_t p) {
    return duration_cast<microseconds>(samples[(samples.size() * p - 1) / 100]).count();
  };
  return {rank(50), rank(95), rank(99)};
}

GoJson counts(const std::map<std::string, int>& values) {
  GoJson::Object fields;
  for (const auto& [name, count] : values) {
    fields.emplace_back(name, count);
  }
  return GoJson::object(std::move(fields));
}
}  // namespace

Summary aggregate(const std::vector<ItemResult>& results, Duration elapsed) {
  Summary summary;
  summary.total = results.size();
  summary.elapsed = elapsed;
  std::vector<Duration> attempts, items, completed;
  for (const auto& item : results) {
    ++summary.finals[item.final];
    summary.discovers += item.discovers;
    summary.transitions += item.transition_errors + static_cast<int>(item.replies.size());
    summary.discover_errors += item.discover_errors;
    summary.transition_errors += item.transition_errors;
    summary.bytes += item.bytes;
    items.push_back(item.latency);
    if (item.final == "COMPLETED") {
      completed.push_back(item.latency);
    }
    for (const auto& [outcome, latency] : item.replies) {
      ++summary.outcomes[transition_outcome_name(outcome)];
      attempts.push_back(latency);
    }
  }
  double seconds_elapsed = duration<double>(elapsed).count();
  if (seconds_elapsed > 0) {
    summary.completed_rate = static_cast<double>(completed.size()) / seconds_elapsed;
    summary.finished_rate = static_cast<double>(items.size()) / seconds_elapsed;
    summary.attempt_rate = summary.transitions / seconds_elapsed;
    summary.mib_rate = static_cast<double>(summary.bytes) / kMiB / seconds_elapsed;
  }
  summary.attempts = percentiles(attempts);
  summary.items = percentiles(items);
  summary.completed = percentiles(completed);
  return summary;
}

Result<std::string> Summary::json() const {
  GoJson::Object fields{{"items_total", total},
                        {"items_by_final", counts(finals)},
                        {"discover_attempts", discovers},
                        {"transition_attempts", transitions},
                        {"transition_attempts_by_outcome", counts(outcomes)},
                        {"transport_errors", GoJson::object({{"discover", discover_errors},
                                                             {"transition", transition_errors}})},
                        {"completed_objects_per_sec", completed_rate},
                        {"finished_items_per_sec", finished_rate},
                        {"transition_attempts_per_sec", attempt_rate},
                        {"completed_logical_bytes", bytes},
                        {"completed_logical_mib_per_sec", mib_rate}};
  auto add = [&](const std::string& prefix, const Percentiles& values) {
    auto number = [](std::optional<std::int64_t> v) { return v ? GoJson(*v) : GoJson(nullptr); };
    fields.emplace_back(prefix + "_latency_p50_us", number(values.p50));
    fields.emplace_back(prefix + "_latency_p95_us", number(values.p95));
    fields.emplace_back(prefix + "_latency_p99_us", number(values.p99));
  };
  add("transition_attempt", attempts);
  add("item", items);
  add("completed_item", completed);
  fields.emplace_back("elapsed_us", duration_cast<microseconds>(elapsed).count());
  return go_json_dump(GoJson::object(std::move(fields)), true);
}

void Summary::print(std::ostream& out) const {
  auto table = [&](const auto& values) {
    for (const auto& [name, count] : values) {
      out << std::format("  - {:25}: {}\n", name, count);
    }
  };
  auto latencies = [&](const Percentiles& values) {
    auto text = [](std::optional<std::int64_t> v) {
      return v ? duration_text(microseconds(*v)) : "n/a";
    };
    out << std::format("  - p50: {}, p95: {}, p99: {}\n", text(values.p50), text(values.p95),
                       text(values.p99));
  };
  out << "\n================ RAMP BENCHMARK SUMMARY ================\n"
      << "Elapsed:                       " << duration_text(elapsed) << "\n"
      << "Total Input Items:             " << total << "\nItems by Final Result:\n";
  table(finals);
  out << "Discover Attempts:             " << discovers << "\n"
      << "Transition Attempts:           " << transitions << "\nTransition Attempts by Outcome:\n";
  table(outcomes);
  out << std::format(
      "Transport Errors:              discover={}, transition={}\nThroughput:\n"
      "  - Completed objects/sec:     {:.2f}\n"
      "  - Finished items/sec:        {:.2f}\n"
      "  - Transition attempts/sec:   {:.2f}\n"
      "  - Completed logical data:    {:.2f} MiB ({:.2f} MiB/s)\n",
      discover_errors, transition_errors, completed_rate, finished_rate, attempt_rate,
      static_cast<double>(bytes) / kMiB, mib_rate);
  out << "Transition Attempt Latencies:\n";
  latencies(attempts);
  out << "Total Item Latencies (all items):\n";
  latencies(items);
  out << "Completed Item Latencies:\n";
  latencies(completed);
  out << "========================================================\n";
}
}  // namespace tiering::tools
