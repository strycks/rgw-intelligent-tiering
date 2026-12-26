// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "tiering/error.h"
#include "tiering/store.h"

namespace tiering {
struct RadosOptions {
  std::string cluster = "ceph";
  std::string conf;
  std::string identity;
  std::string keyring;
  int osd_timeout_seconds = 0;
  int mon_timeout_seconds = 0;
  std::string state_pool;
  std::string schedule_pool;
  std::string counter_pool;
  std::string control_pool;
  std::string base_namespace;
};

class RadosCluster {
 public:
  static Result<RadosCluster> connect(const RadosOptions& options);
  Result<std::unique_ptr<StateStore>> state(std::int64_t day_seconds) const;
  Result<std::unique_ptr<ScheduleStore>> schedule(std::int64_t day_seconds) const;
  Result<std::unique_ptr<CounterStore>> counter(std::int64_t day_seconds) const;
  Result<std::unique_ptr<ControlStore>> control(std::int64_t day_seconds) const;
  Result<std::unique_ptr<ModeStore>> mode() const;

 private:
  RadosCluster() = default;
  struct Connection;
  std::shared_ptr<Connection> connection_;
};
}  // namespace tiering
