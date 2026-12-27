// SPDX-License-Identifier: LGPL-2.1-or-later
#include <signal.h>

#include <atomic>
#include <csignal>
#include <ctime>
#include <expected>
#include <format>
#include <iostream>
#include <memory>
#include <random>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

#include "commands.h"
#include "tiering/agent/config.h"
#include "tiering/agent/worker.h"
#include "tiering/clock.h"
#include "tiering/error.h"
#include "tiering/go_json.h"
#include "tiering/rados_cluster.h"
#include "tiering/store.h"

namespace tiering::agent::cli {
int failure(std::string_view step, std::string_view message, int code) {
  std::cout << go_json_dump(
                   GoJson::object({{"error", message}, {"event", "startup_error"}, {"step", step}}))
                   .value()
            << "\n"
            << std::flush;
  return code;
}

namespace {
std::string rados_error(const Error& error) {
  return std::format("rados: ret={}, {}", -error.code, std::generic_category().message(error.code));
}

std::unexpected<Error> pool_error(std::string_view kind, const std::string& pool, const Error& e) {
  return fail(e.kind,
              std::format("open {} pool {}: {}", kind, go_json_dump(pool, false, false).value(),
                          rados_error(e)),
              e.code);
}
}  // namespace

Result<std::unique_ptr<ScheduleStore>> Context::schedule_store() const {
  auto store = cluster.schedule(ds);
  if (!store) {
    return pool_error("schedule", config.schedule_pool, store.error());
  }
  return store;
}

Result<WorkerResources> Context::stores() const {
  auto state = cluster.state(ds);
  if (!state) {
    return pool_error("state", config.state_pool, state.error());
  }
  auto counter = cluster.counter(ds);
  if (!counter) {
    return pool_error("counter", config.counter_pool, counter.error());
  }
  auto schedule = schedule_store();
  if (!schedule) {
    return std::unexpected(schedule.error());
  }
  auto control = cluster.control(ds);
  if (!control) {
    return pool_error("control", config.control_pool, control.error());
  }
  return WorkerResources{std::move(*state), std::move(*counter), std::move(*schedule),
                         std::move(*control), std::mt19937_64(std::random_device{}())};
}

namespace {
struct Signals {
  std::atomic<bool> ready = false;
  std::stop_source shutdown;
  std::jthread waiter;

  // Block before librados creates threads. During startup re-deliver the signal
  // with its default disposition, even if connect is blocked.
  int watch() {
    sigset_t mask{};
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);
    int rc = pthread_sigmask(SIG_BLOCK, &mask, nullptr);
    if (rc != 0) {
      return rc;
    }
    waiter = std::jthread([this, mask](const std::stop_token& stop) {
      const timespec timeout{0, 25000000};
      while (!stop.stop_requested()) {
        int sig = sigtimedwait(&mask, nullptr, &timeout);
        if (sig == SIGINT || sig == SIGTERM) {
          if (!ready.load()) {
            pthread_sigmask(SIG_UNBLOCK, &mask, nullptr);
            std::raise(sig);
          }
          shutdown.request_stop();
          return;
        }
      }
    });
    return 0;
  }
};

int connected(const Options& options, const Config& c, Signals& signals) {
  auto cluster =
      RadosCluster::connect({c.ceph_cluster, c.ceph_conf, c.ceph_identity, c.keyring_path,
                             static_cast<int>(c.rados_osd_op_timeout_seconds),
                             static_cast<int>(c.rados_mon_op_timeout_seconds), c.state_pool,
                             c.schedule_pool, c.counter_pool, c.control_pool, c.base_namespace});
  if (!cluster) {
    return failure("rados_connect", "conn.Connect error: " + rados_error(cluster.error()));
  }
  auto store = cluster->mode();
  if (!store) {
    return failure("rados_connect",
                   "conn.OpenIOContext(mode pool) error: " + rados_error(store.error()));
  }
  auto cmd = options.command;
  if (cmd == Command::Get || cmd == Command::Set) {
    return mode(**store, c, options.day);
  }
  auto ds = (*store)->read_day_seconds();
  store->reset();
  if (!ds) {
    return mode_error(ds.error());
  }
  if (auto valid = validate_day_seconds(c, *ds); !valid) {
    return failure("validate_ds", "config validation error: " + valid.error().message, 2);
  }
  auto ids = parse_ingress_ids(c.ingress_ids_file);
  if (!ids) {
    return failure("read_ingress_ids", "ingress IDs error: " + ids.error().message, 2);
  }
  SystemClock clock;
  Context ctx{options, c, *cluster, *ds, *ids, clock, [&] {
                signals.ready = true;
                return signals.shutdown.get_token();
              }};
  if (cmd == Command::Run || cmd == Command::Once) {
    return execute(ctx);
  }
  auto stores = ctx.stores();
  if (!stores) {
    return failure("open_stores", stores.error().message);
  }
  if (cmd == Command::Inspect) {
    return inspect(ctx, *stores);
  }
  if (cmd == Command::Reconcile) {
    return reconcile(ctx, *stores);
  }
  return evaluate(ctx, std::move(*stores));
}
}  // namespace

int start(const Options& options, const std::string& path) {
  auto cmd = options.command;
  auto config =
      cmd == Command::Get || cmd == Command::Set ? load_mode_config(path) : load_config(path);
  if (!config) {
    return failure("config_parse", "config validation error: " + config.error().message, 2);
  }
  Signals signals;
  if ((cmd == Command::Run || cmd == Command::Once) && signals.watch() != 0) {
    return failure("signals", "cannot block shutdown signals");
  }
  int status = connected(options, *config, signals);
  if (cmd == Command::Run && status == 0) {
    std::cout << R"({"event":"shutdown"})" << "\n" << std::flush;
  }
  return status;
}
}  // namespace tiering::agent::cli
