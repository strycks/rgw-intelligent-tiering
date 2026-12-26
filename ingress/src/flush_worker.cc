// SPDX-License-Identifier: LGPL-2.1-or-later
#include <condition_variable>
#include <format>
#include <mutex>
#include <stop_token>
#include <string_view>
#include <utility>

#include "pipeline_internal.h"
#include "tiering/bounded_queue.h"
#include "tiering/error.h"
#include "tiering/ingress/metrics.h"
#include "tiering/ingress/pipeline.h"

namespace tiering::ingress {

void Manager::discard_batch(const DeltaBatch& batch) noexcept {
  if (batch.empty()) {
    return;
  }
  metrics_.add(Metric::kShutdownDroppedDelta, detail::sum_batch_delta(batch));
}

void Manager::run_flush_worker(Worker& worker, const std::stop_token& stop) {
  const detail::ScopeExit finish([this] { worker_tracker_->mark_done(); });

  auto drain_flush_queue = [&] {
    while (auto remaining = worker.flush_queue.try_pop()) {
      discard_batch(*remaining);
    }
  };

  for (;;) {
    PopResult<DeltaBatch> popped = worker.flush_queue.pop(stop);
    if (popped.status == PopStatus::kClosed) {
      return;
    }
    if (popped.status == PopStatus::kStopped) {
      drain_flush_queue();
      return;
    }
    if (popped.status != PopStatus::kItem || !popped.item.has_value()) {
      continue;
    }

    DeltaBatch batch = std::move(*popped.item);
    if (stop.stop_requested()) {
      discard_batch(batch);
      drain_flush_queue();
      return;
    }

    const Result<void> result = worker.sink->flush_batch(batch, stop);
    if (result) {
      continue;
    }

    if (stop.stop_requested()) {
      worker.sink->release_prepared_chunks();
      discard_batch(batch);
      drain_flush_queue();
      return;
    }

    const std::string_view err_class = detail::classify_sink_error(result.error().kind);
    const std::string_view phase =
        result.error().phase.empty() ? std::string_view("flush") : result.error().phase;
    log_message(std::format(
        "worker parked: worker={} phase={} class={} cause={} action=await_shutdown_restart",
        worker.id, phase, err_class, result.error().message));

    metrics_.set_gauge(Metric::kReadyState, 0);
    metrics_.inc(Metric::kPermanentErrors);
    metrics_.add_gauge(Metric::kParkedWorkers, 1);
    if (hooks_.on_worker_parked) {
      hooks_.on_worker_parked(worker.id);
    }

    std::mutex park_mutex;
    std::condition_variable_any park_cv;
    std::unique_lock park_lock(park_mutex);
    park_cv.wait(park_lock, stop, [] { return false; });

    metrics_.add_gauge(Metric::kParkedWorkers, -1);
    worker.sink->release_prepared_chunks();
    discard_batch(batch);
    drain_flush_queue();
    return;
  }
}

}  // namespace tiering::ingress
