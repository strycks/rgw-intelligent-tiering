// SPDX-License-Identifier: LGPL-2.1-or-later
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <expected>
#include <format>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "ramp.h"
#include "tiering/error.h"
#include "tiering/transition.h"
#include "tiering/transition_protocol.h"

namespace tiering::tools {
namespace {
using namespace std::chrono_literals;
using Outcome = TransitionOutcome;

bool retryable(Outcome outcome) {
  switch (outcome) {
    case Outcome::kBusy:
    case Outcome::kOverloaded:
    case Outcome::kRetryable:
    case Outcome::kUnknown:
    case Outcome::kShuttingDown:
    case Outcome::kInternalError:
      return true;
    default:
      return false;
  }
}

std::string hex(std::string_view text) {
  std::string result;
  for (unsigned char byte : text) {
    result += std::format("{:02x}", byte);
  }
  return result;
}
}  // namespace

ItemResult Runner::process(int worker, TransitionRequest request) const {
  auto start = clock.steady_now();
  ItemResult result;
  // The original job ID formats an already hex-encoded prefix as hexadecimal.
  request.job_id =
      std::format("ramp-w{}-{}", worker, hex(hex(request.object.storage_key.substr(0, 8))));
  auto attempt = [&](bool discover) {
    constexpr int kRetries = 10;
    for (int i = 0;; ++i) {
      auto before = clock.steady_now();
      auto response = discover ? client.discover(request, timeout, {})
                               : client.transition(request, timeout, {});
      if (discover) {
        ++result.discovers;
      }
      if (!response) {
        if (discover) {
          ++result.discover_errors;
        } else {
          ++result.transition_errors;
        }
        if (i == kRetries) {
          result.final = discover ? "DISCOVER_TRANSPORT_EXHAUSTED" : "TRANSPORT_EXHAUSTED";
          return;
        }
      } else {
        auto outcome = response->outcome;
        if (!discover) {
          result.replies.emplace_back(outcome, clock.steady_now() - before);
        }
        if (discover && outcome == Outcome::kDiscovered) {
          if (!response->snapshot) {
            result.final = "DISCOVER_NO_SNAPSHOT";
          } else {
            request.expected_mtime_ns = response->snapshot->mtime_ns;
          }
          return;
        }
        if (!retryable(outcome)) {
          if (discover) {
            result.final = "DISCOVER_" + transition_outcome_name(outcome);
          } else {
            result.final = outcome == Outcome::kDiscovered ? "PROTOCOL_ERROR"
                                                           : transition_outcome_name(outcome);
            if (outcome == Outcome::kCompleted && response->snapshot) {
              result.bytes = response->snapshot->size;
            }
          }
          return;
        }
        if (i == kRetries) {
          result.final = discover ? "DISCOVER_RETRIES_EXHAUSTED"
                                  : "RETRIES_EXHAUSTED_" + transition_outcome_name(outcome);
          return;
        }
      }
      clock.sleep_for(jitter(std::min(100ms * (1 << i), 5000ms)), {});
    }
  };
  if (discover_first) {
    auto target = std::exchange(request.target_storage_class, {});
    request.job_id += "-disc";
    attempt(true);
    request.job_id.resize(request.job_id.size() - 5);
    request.target_storage_class = std::move(target);
  }
  if (result.final.empty()) {
    attempt(false);
  }
  result.latency = clock.steady_now() - start;
  return result;
}

Result<std::vector<ItemResult>> Runner::run(int concurrency, const Items& items) const {
  if (auto valid = validate_flags(concurrency, timeout); !valid) {
    return std::unexpected(valid.error());
  }
  std::vector<ItemResult> results(items.size());
  std::atomic<std::size_t> next{};
  auto consume = [&](int worker) {
    while (true) {
      auto index = next.fetch_add(1, std::memory_order_relaxed);
      if (index >= items.size()) {
        return;
      }
      results[index] = process(worker, items[index]);
    }
  };
  {
    const auto target = std::min<std::size_t>(static_cast<std::size_t>(concurrency), items.size());
    std::vector<std::jthread> workers;
    if (target > 1) {
      workers.reserve(target - 1);
    }
    for (std::size_t worker = 1; worker < target; ++worker) {
      try {
        workers.emplace_back(consume, static_cast<int>(worker));
      } catch (const std::system_error&) {
        // Already dispatched transitions cannot be rolled back. Finish with the workers available.
        break;
      }
    }
    consume(0);
  }
  return results;
}
}  // namespace tiering::tools
