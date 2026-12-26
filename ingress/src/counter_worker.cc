// SPDX-License-Identifier: LGPL-2.1-or-later
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <mutex>
#include <optional>
#include <random>
#include <stop_token>
#include <utility>

#include "pipeline_internal.h"
#include "tiering/bounded_queue.h"
#include "tiering/clock.h"
#include "tiering/ingress/metrics.h"
#include "tiering/ingress/pipeline.h"
#include "tiering/ingress/retry.h"

namespace tiering::ingress {
namespace {

std::size_t identity_bytes(const QueuedEvent& event) noexcept {
  return event.id.bucket.tenant.size() + event.id.bucket.instance.size() +
         event.id.storage_key.size() + event.bucket_name.size();
}

std::size_t clamp_limit_to_size_t(std::int64_t limit) noexcept {
  if (limit <= 0) {
    return 0;
  }
  if (static_cast<std::uint64_t>(limit) > std::numeric_limits<std::size_t>::max()) {
    return std::numeric_limits<std::size_t>::max();
  }
  return static_cast<std::size_t>(limit);
}

}  // namespace

void Manager::discard_active(const DeltaBatch& active, std::size_t active_bytes, Metric drop_metric,
                             bool exhausted_handoff) noexcept {
  if (active.empty()) {
    return;
  }
  const std::uint64_t lost_delta = detail::sum_batch_delta(active);
  if (exhausted_handoff) {
    metrics_.inc(Metric::kHandoffRetryExhausted);
  }
  metrics_.add(drop_metric, lost_delta);
  metrics_.add_gauge(Metric::kActiveKeys, -static_cast<std::int64_t>(active.size()));
  metrics_.add_gauge(Metric::kActiveIdentityBytes, -static_cast<std::int64_t>(active_bytes));
}

void Manager::run_counter_worker(Worker& worker, const std::stop_token& stop) {
  // Counter worker is the sole owner of flush_queue and always closes it on exit.
  const detail::ScopeExit finish([this, &worker] {
    worker.flush_queue.close();
    worker_tracker_->mark_done();
  });

  DeltaBatch active;
  std::size_t active_bytes = 0;

  bool retrying = false;
  std::optional<RetryBudget> handoff_budget;
  std::optional<SteadyTime> retry_deadline;
  SteadyTime flush_deadline = deadline_after(clock_.steady_now(), config_.flush_interval());

  const std::uint64_t seed =
      hooks_.rng_seed ? hooks_.rng_seed(worker.id)
                      : (static_cast<std::uint64_t>(clock_.now().time_since_epoch().count()) ^
                         static_cast<std::uint64_t>(worker.id));
  std::mt19937_64 prng(seed);
  const RandomSource rng = [&prng](std::int64_t inclusive_max) {
    std::uniform_int_distribution<std::int64_t> dist(0, inclusive_max);
    return dist(prng);
  };

  auto reset_handoff = [&] {
    retrying = false;
    handoff_budget.reset();
    retry_deadline.reset();
  };

  auto fail_handoff = [&] {
    discard_active(active, active_bytes, Metric::kDroppedDeltaHandoff, true);
    active = DeltaBatch{};
    active_bytes = 0;
    reset_handoff();
    if (hooks_.on_handoff_exhausted) {
      hooks_.on_handoff_exhausted(worker.id);
    }
  };

  auto attempt_handoff = [&] {
    if (active.empty()) {
      return;
    }

    if (!handoff_budget) {
      handoff_budget.emplace(clock_, config_.handoff_max_attempts, config_.handoff_max_elapsed(),
                             config_.retry_base(), config_.retry_max());
      retrying = false;
    }

    if (!handoff_budget->can_attempt()) {
      fail_handoff();
      return;
    }

    handoff_budget->record_attempt();
    metrics_.inc(Metric::kHandoffRetryAttempts);

    const std::size_t key_count = active.size();
    const std::size_t byte_count = active_bytes;
    if (worker.flush_queue.try_push(std::move(active))) {
      active = DeltaBatch{};
      active_bytes = 0;
      metrics_.add_gauge(Metric::kActiveKeys, -static_cast<std::int64_t>(key_count));
      metrics_.add_gauge(Metric::kActiveIdentityBytes, -static_cast<std::int64_t>(byte_count));
      reset_handoff();
      if (hooks_.on_handoff_success) {
        hooks_.on_handoff_success(worker.id);
      }
      return;
    }

    retrying = true;
    if (!handoff_budget->can_attempt()) {
      fail_handoff();
      return;
    }

    const auto delay = handoff_budget->next_delay(rng);
    if (delay <= std::chrono::nanoseconds::zero()) {
      fail_handoff();
      return;
    }

    retry_deadline = deadline_after(clock_.steady_now(), delay);
    if (hooks_.on_handoff_retry_scheduled) {
      hooks_.on_handoff_retry_scheduled(worker.id, *retry_deadline, handoff_budget->attempts());
    }
  };

  auto wait_for_retry_after_close = [&] {
    std::mutex retry_mutex;
    std::condition_variable_any retry_cv;
    while (retrying && !active.empty()) {
      if (stop.stop_requested()) {
        discard_active(active, active_bytes, Metric::kShutdownDroppedDelta, false);
        active = DeltaBatch{};
        active_bytes = 0;
        reset_handoff();
        return;
      }
      if (!retry_deadline || clock_.steady_now() >= *retry_deadline) {
        attempt_handoff();
        continue;
      }
      std::unique_lock lock(retry_mutex);
      clock_.wait_until(lock, retry_cv, *retry_deadline, stop, [] { return false; });
    }
  };

  const std::size_t max_keys = clamp_limit_to_size_t(config_.active_max_keys);
  const std::size_t max_bytes = clamp_limit_to_size_t(config_.active_max_identity_bytes);

  for (;;) {
    if (stop.stop_requested()) {
      discard_active(active, active_bytes, Metric::kShutdownDroppedDelta, false);
      return;
    }

    const SteadyTime now = clock_.steady_now();
    const SteadyTime next_deadline =
        (retrying && retry_deadline) ? *retry_deadline : flush_deadline;

    if (now >= next_deadline) {
      if (retrying) {
        attempt_handoff();
      } else {
        flush_deadline = deadline_after(now, config_.flush_interval());
        attempt_handoff();
      }
      continue;
    }

    const PopResult<QueuedEvent> popped = worker.events.pop_until(clock_, next_deadline, stop);

    switch (popped.status) {
      case PopStatus::kStopped:
        discard_active(active, active_bytes, Metric::kShutdownDroppedDelta, false);
        return;

      case PopStatus::kClosed:
        if (!active.empty()) {
          if (!retrying) {
            attempt_handoff();
          }
          wait_for_retry_after_close();
        }
        return;

      case PopStatus::kTimeout:
        continue;

      case PopStatus::kItem: {
        if (!popped.item.has_value()) {
          continue;
        }
        const QueuedEvent& event = popped.item.value();
        auto it = active.find(event.id);
        if (it != active.end()) {
          if (it->second.count < std::numeric_limits<std::int64_t>::max()) {
            ++it->second.count;
          } else {
            metrics_.inc(Metric::kDeltaOverflowDrop);
          }
          if (hooks_.on_event_accepted) {
            hooks_.on_event_accepted(worker.id);
          }
        } else {
          const std::size_t key_len = identity_bytes(event);
          const auto exceeds_limits = [&] {
            if (active.size() >= max_keys) {
              return true;
            }
            if (!active.empty() &&
                (active_bytes > max_bytes || key_len > max_bytes - active_bytes)) {
              return true;
            }
            return false;
          };

          if (exceeds_limits()) {
            if (!retrying) {
              attempt_handoff();
            }
            if (exceeds_limits()) {
              metrics_.inc(Metric::kActiveLimitDrop);
              if (hooks_.on_event_dropped_limit) {
                hooks_.on_event_dropped_limit(worker.id);
              }
              continue;
            }
          }

          active.emplace(event.id, DeltaEntry{.bucket_name = event.bucket_name, .count = 1});
          active_bytes += key_len;
          metrics_.add_gauge(Metric::kActiveKeys, 1);
          metrics_.add_gauge(Metric::kActiveIdentityBytes, static_cast<std::int64_t>(key_len));
          if (hooks_.on_event_accepted) {
            hooks_.on_event_accepted(worker.id);
          }
        }

        if (!retrying && (active.size() >= max_keys || active_bytes >= max_bytes)) {
          attempt_handoff();
        }
        break;
      }
    }
  }
}

}  // namespace tiering::ingress
