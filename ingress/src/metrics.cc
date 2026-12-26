// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/ingress/metrics.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <format>
#include <ostream>
#include <string>

#include "tiering/clock.h"
#include "tiering/ingress/retry.h"

namespace tiering::ingress {

std::uint64_t MetricsSnapshot::get(Metric metric) const noexcept {
  assert(metric_kind(metric) == MetricKind::kCounter);
  return values[static_cast<std::size_t>(metric)];
}

std::int64_t MetricsSnapshot::get_gauge(Metric metric) const noexcept {
  assert(metric_kind(metric) == MetricKind::kGauge);
  return static_cast<std::int64_t>(values[static_cast<std::size_t>(metric)]);
}

std::string MetricsSnapshot::to_json() const {
  std::string out;
  out.reserve(2048);
  out.push_back('{');
  for (std::size_t i = 0; i < kMetricCount; ++i) {
    if (i > 0) {
      out.push_back(',');
    }
    out.push_back('"');
    out.append(kMetricDescriptors[i].name);
    out.append("\":");
    if (kMetricDescriptors[i].kind == MetricKind::kGauge) {
      out.append(std::to_string(static_cast<std::int64_t>(values[i])));
    } else {
      out.append(std::to_string(values[i]));
    }
  }
  out.push_back('}');
  return out;
}

std::string MetricsSnapshot::format_summary(WallTime now) const {
  const auto seconds = std::chrono::floor<std::chrono::seconds>(now);
  return std::format("[{:%Y-%m-%dT%H:%M:%SZ}] INGRESS_METRICS: {}", seconds, to_json());
}

Metrics::Metrics() {
  for (auto& slot : values_) {
    slot.store(0, std::memory_order_relaxed);
  }
}

void Metrics::inc(Metric metric) noexcept { add(metric, 1); }

void Metrics::add(Metric metric, std::uint64_t delta) noexcept {
  assert(metric_kind(metric) == MetricKind::kCounter);
  if (delta == 0) {
    return;
  }
  auto& slot = values_[static_cast<std::size_t>(metric)];
  std::uint64_t cur = slot.load(std::memory_order_relaxed);
  for (;;) {
    const std::uint64_t next = saturating_add(cur, delta);
    if (slot.compare_exchange_weak(cur, next, std::memory_order_relaxed,
                                   std::memory_order_relaxed)) {
      return;
    }
  }
}

void Metrics::add_gauge(Metric metric, std::int64_t delta) noexcept {
  assert(metric_kind(metric) == MetricKind::kGauge);
  auto& slot = values_[static_cast<std::size_t>(metric)];
  // Two's-complement wrap produces identical results to signed addition.
  slot.fetch_add(static_cast<std::uint64_t>(delta), std::memory_order_relaxed);
}

void Metrics::set_gauge(Metric metric, std::int64_t value) noexcept {
  assert(metric_kind(metric) == MetricKind::kGauge);
  values_[static_cast<std::size_t>(metric)].store(static_cast<std::uint64_t>(value),
                                                  std::memory_order_relaxed);
}

std::uint64_t Metrics::get(Metric metric) const noexcept {
  assert(metric_kind(metric) == MetricKind::kCounter);
  return values_[static_cast<std::size_t>(metric)].load(std::memory_order_relaxed);
}

std::int64_t Metrics::get_gauge(Metric metric) const noexcept {
  assert(metric_kind(metric) == MetricKind::kGauge);
  return static_cast<std::int64_t>(
      values_[static_cast<std::size_t>(metric)].load(std::memory_order_relaxed));
}

MetricsSnapshot Metrics::snapshot() const noexcept {
  MetricsSnapshot snap;
  for (std::size_t i = 0; i < kMetricCount; ++i) {
    snap.values[i] = values_[i].load(std::memory_order_relaxed);
  }
  return snap;
}

void Metrics::log_summary(WallTime now, std::ostream& out) const {
  out << snapshot().format_summary(now) << '\n';
}

}  // namespace tiering::ingress
