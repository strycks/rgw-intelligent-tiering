// SPDX-License-Identifier: LGPL-2.1-or-later
#include <signal.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <format>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "flags.h"
#include "tiering/clock.h"
#include "tiering/error.h"
#include "tiering/ingress/config.h"
#include "tiering/ingress/control_cache.h"
#include "tiering/ingress/flusher.h"
#include "tiering/ingress/metrics.h"
#include "tiering/ingress/pipeline.h"
#include "tiering/ingress/process_lock.h"
#include "tiering/rados_cluster.h"
#include "tiering/rados_names.h"
#include "tiering/store.h"

namespace {

using namespace std::chrono_literals;

constexpr auto kMetricsInterval = 10s;

struct WorkerStores {
  std::unique_ptr<tiering::ControlStore> control;
  std::unique_ptr<tiering::CounterStore> counter;
  std::unique_ptr<tiering::ScheduleStore> schedule;
};

void log_line(std::string_view message) { std::cerr << message << '\n' << std::flush; }

int clamp_timeout_seconds(std::int64_t seconds) noexcept {
  return static_cast<int>(std::clamp<std::int64_t>(seconds, 0, std::numeric_limits<int>::max()));
}

struct timespec to_timespec(std::chrono::nanoseconds duration) noexcept {
  const auto clamped = std::max(duration, std::chrono::nanoseconds::zero());
  const auto secs = std::chrono::floor<std::chrono::seconds>(clamped);
  const auto nsecs = clamped - secs;
  return timespec{
      .tv_sec = static_cast<std::time_t>(secs.count()),
      .tv_nsec = static_cast<long>(nsecs.count()),
  };
}

// Startup can block inside librados. Preserve default signal termination until the manager
// can drain requests. A signal consumed during handover must still be delivered.
void wait_during_startup(const std::stop_token& stop, const sigset_t& mask) {
  const auto timeout = to_timespec(25ms);
  while (!stop.stop_requested()) {
    const int sig = ::sigtimedwait(&mask, nullptr, &timeout);
    if (sig == SIGINT || sig == SIGTERM) {
      sigset_t received{};
      sigemptyset(&received);
      sigaddset(&received, sig);
      ::pthread_sigmask(SIG_UNBLOCK, &received, nullptr);
      std::raise(sig);
      ::_exit(1);
    }
  }
}

int wait_for_signal_with_metrics(const sigset_t& mask, tiering::ingress::Manager& mgr,
                                 tiering::ingress::Metrics& metrics, tiering::Clock& clock) {
  tiering::SteadyTime next_metrics = tiering::deadline_after(clock.steady_now(), kMetricsInterval);
  for (;;) {
    const tiering::SteadyTime now = clock.steady_now();
    if (now >= next_metrics) {
      mgr.update_pipeline_metrics();
      metrics.log_summary(clock.now(), std::cerr);
      std::cerr.flush();
      next_metrics = tiering::deadline_after(now, kMetricsInterval);
    }

    const timespec timeout = to_timespec(next_metrics - now);
    const int sig = ::sigtimedwait(&mask, nullptr, &timeout);
    if (sig == SIGINT || sig == SIGTERM) {
      return sig;
    }
    if (sig < 0 && errno != EAGAIN && errno != EINTR) {
      log_line(std::format("Fatal: sigtimedwait failed: errno={}", errno));
      return SIGTERM;
    }
  }
}

}  // namespace

int main(int argc, char** argv) {
  tiering::tools::Flags flags{{"config", {"", "Path to strict JSON configuration file"}}};
  if (auto status = tiering::tools::parse_flags(argc, argv, flags)) {
    return *status;
  }
  const auto& config_path = flags.at("config").value;
  if (config_path.empty()) {
    log_line("Fatal: --config flag is required");
    return 1;
  }

  auto cfg_res = tiering::ingress::load_config(config_path);
  if (!cfg_res) {
    log_line(std::format("Fatal: failed to load config: {}", cfg_res.error().message));
    return 1;
  }
  tiering::ingress::Config cfg = std::move(*cfg_res);

  if (const auto id_res = cfg.load_ingress_id(); !id_res) {
    log_line(std::format("Fatal: failed to load ingress ID from {}: {}", cfg.ingress_id_file,
                         id_res.error().message));
    return 1;
  }

  // Block SIGINT and SIGTERM before connecting to RADOS or spawning any thread so every thread
  // inherits the mask and the main thread receives shutdown signals via sigtimedwait.
  sigset_t sigmask{};
  sigemptyset(&sigmask);
  sigaddset(&sigmask, SIGINT);
  sigaddset(&sigmask, SIGTERM);
  if (const int rc = ::pthread_sigmask(SIG_BLOCK, &sigmask, nullptr); rc != 0) {
    log_line(std::format("Fatal: failed to block shutdown signals: errno={}", rc));
    return 1;
  }

  std::jthread startup(wait_during_startup, sigmask);

  // Acquire exclusive process lock before connecting to RADOS.
  auto lock_res = tiering::ingress::ProcessLock::acquire(cfg.lock_path);
  if (!lock_res) {
    log_line(std::format("Fatal: process lock acquisition failed: {}", lock_res.error().message));
    return 1;
  }

  const tiering::RadosOptions rados_opts{
      .cluster = cfg.ceph_cluster,
      .conf = cfg.ceph_conf,
      .identity = cfg.ceph_identity,
      .keyring = cfg.keyring_path,
      .osd_timeout_seconds = clamp_timeout_seconds(cfg.rados_osd_op_timeout_seconds),
      .mon_timeout_seconds = clamp_timeout_seconds(cfg.rados_mon_op_timeout_seconds),
      .state_pool = cfg.state_pool,
      .schedule_pool = cfg.schedule_pool,
      .counter_pool = cfg.counter_pool,
      .control_pool = cfg.control_pool,
      .base_namespace = cfg.base_namespace,
  };

  auto cluster_res = tiering::RadosCluster::connect(rados_opts);
  if (!cluster_res) {
    lock_res->release();
    log_line(std::format("Fatal: initialize store failed: {}", cluster_res.error().message));
    return 1;
  }
  std::optional<tiering::RadosCluster> cluster(std::move(*cluster_res));

  // Read cluster-wide day length once at startup.
  auto mode_res = cluster->mode();
  if (!mode_res) {
    cluster.reset();
    lock_res->release();
    log_line(std::format("Fatal: initialize store failed: {}", mode_res.error().message));
    return 1;
  }
  const auto day_res = (*mode_res)->read_day_seconds();
  mode_res->reset();
  if (!day_res) {
    cluster.reset();
    lock_res->release();
    if (day_res.error().kind == tiering::ErrorKind::kInvalid) {
      log_line(std::format("Fatal: tiering mode corrupt: {}", day_res.error().message));
      return 2;
    }
    log_line(std::format("Fatal: initialize store failed: {}", day_res.error().message));
    return 1;
  }

  cfg.day_seconds = *day_res;
  cfg.namespace_name = tiering::effective_namespace(cfg.base_namespace, cfg.day_seconds);

  std::vector<WorkerStores> stores;
  stores.reserve(static_cast<std::size_t>(cfg.worker_shard_cnt));
  for (int i = 0; i < cfg.worker_shard_cnt; ++i) {
    auto ctrl = cluster->control(cfg.day_seconds);
    auto cnt = cluster->counter(cfg.day_seconds);
    auto sch = cluster->schedule(cfg.day_seconds);
    if (!ctrl || !cnt || !sch) {
      const std::string& msg = !ctrl  ? ctrl.error().message
                               : !cnt ? cnt.error().message
                                      : sch.error().message;
      stores.clear();
      cluster.reset();
      lock_res->release();
      log_line(std::format("Fatal: initialize store failed: {}", msg));
      return 1;
    }
    stores.push_back(WorkerStores{
        .control = std::move(*ctrl),
        .counter = std::move(*cnt),
        .schedule = std::move(*sch),
    });
  }

  tiering::SystemClock clock;
  tiering::ingress::Metrics metrics;
  tiering::ingress::ControlCache control_cache(clock, metrics);

  std::vector<std::unique_ptr<tiering::ingress::BatchSink>> sinks;
  sinks.reserve(stores.size());
  for (std::size_t i = 0; i < stores.size(); ++i) {
    sinks.push_back(std::make_unique<tiering::ingress::Flusher>(
        static_cast<int>(i), cfg, *stores[i].control, *stores[i].counter, *stores[i].schedule,
        control_cache, metrics, clock));
  }

  log_line(std::format(
      "Starting rgw-tiering-ingress (ID: {}, Workers: {}, StatePool: {}, ControlPool: {}, "
      "CounterPool: {}, SchedulePool: {}, DaySeconds: {}, Namespace: {})...",
      cfg.ingress_id, cfg.worker_shard_cnt, cfg.state_pool, cfg.control_pool, cfg.counter_pool,
      cfg.schedule_pool, cfg.day_seconds, cfg.namespace_name));

  tiering::ingress::ManagerHooks hooks;
  hooks.log = [](std::string_view msg) { log_line(msg); };
  tiering::ingress::Manager mgr(cfg, std::move(sinks), metrics, clock, std::move(hooks));
  mgr.set_process_lock(std::move(*lock_res));

  if (const auto start_res = mgr.start(); !start_res) {
    stores.clear();
    cluster.reset();
    mgr.release_process_lock();
    log_line(std::format("Fatal: failed to start ingest manager: {}", start_res.error().message));
    return 1;
  }

  startup.request_stop();
  startup.join();
  log_line(std::format("Ingress service ready on socket: {}", cfg.socket_path));

  const int sig = wait_for_signal_with_metrics(sigmask, mgr, metrics, clock);
  const std::string_view sig_name = (sig == SIGINT) ? "SIGINT" : "SIGTERM";
  log_line(std::format("Received signal {}, initiating graceful shutdown (grace: {}ms)...",
                       sig_name, cfg.shutdown_grace_ms));

  const tiering::ingress::ShutdownResult stop_res = mgr.stop(cfg.shutdown_grace());
  if (!stop_res.workers_joined) {
    const std::string_view reason =
        stop_res.error ? std::string_view(stop_res.error->message) : std::string_view("unknown");
    log_line(std::format(
        "FATAL: shutdown deadline exceeded, workers still active: {}. Skipping store close to "
        "protect live handles.",
        reason));
    std::cout.flush();
    std::cerr.flush();
    std::fflush(nullptr);
    ::_exit(1);
  }

  // Workers joined safely: close stores and cluster connection before releasing the process lock.
  stores.clear();
  cluster.reset();
  mgr.release_process_lock();

  metrics.log_summary(clock.now(), std::cerr);
  std::cerr.flush();

  if (!stop_res.drain_completed || stop_res.error.has_value()) {
    const std::string_view reason =
        stop_res.error ? std::string_view(stop_res.error->message) : std::string_view("unknown");
    log_line(std::format("ERROR: shutdown incomplete (pending work was cancelled or dropped): {}",
                         reason));
    return 2;
  }

  log_line("Ingress service terminated cleanly.");
  std::cout << "Shutdown complete.\n" << std::flush;
  return 0;
}
