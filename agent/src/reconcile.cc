// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/agent/reconcile.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <map>
#include <optional>
#include <ostream>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tiering/agent/dispatch.h"
#include "tiering/agent/job.h"
#include "tiering/agent/metrics.h"
#include "tiering/agent/object_oid.h"
#include "tiering/bucket_control.h"
#include "tiering/error.h"
#include "tiering/go_json.h"
#include "tiering/identity.h"
#include "tiering/rados_names.h"
#include "tiering/store.h"
#include "tiering/tiering_state.h"

namespace tiering::agent {
namespace {
struct Group {
  StateOid id;
  std::map<std::size_t, std::string> streams;
};

struct Cursor {
  std::string oid;
  Page<KeyValue> page{{}, true};
  std::size_t pos = 0;

  bool empty() const { return pos == page.entries.size(); }
  const KeyValue& front() const { return page.entries[pos]; }
  std::string_view after() const {
    return page.entries.empty() ? std::string_view{} : std::string_view(page.entries.back().key);
  }
};

auto cancelled() { return fail(ErrorKind::kCancelled, "reconcile stopped"); }

struct Scan {
  const Reconciler& r;
  bool dry_run;
  std::ostream& output;
  std::stop_token stop;
  std::int64_t today;
  Limiter limiter;
  ReconcileSummary summary{};
  std::map<BucketId, BucketControl> controls{};
  std::map<std::string, Group> groups{};

  void log(GoJson::Object fields) {
    if (auto line = go_json_dump(GoJson::object(std::move(fields)))) {
      output << *line << '\n';
    }
  }

  Result<void> list(ObjectLister& pool, std::string_view what, const ObjectVisitor& visit) {
    if (limiter.wait(stop).stopped) {
      return cancelled();
    }
    std::size_t names = 0;
    auto result = pool.list_objects(
        [&](std::string_view oid) -> Result<void> {
          if (stop.stop_requested() || (++names % 1000 == 0 && limiter.wait(stop).stopped)) {
            return cancelled();
          }
          return visit(oid);
        },
        stop);
    if (stop.stop_requested()) {
      return cancelled();
    }
    if (!result && result.error().kind != ErrorKind::kCancelled) {
      result.error().message = "error listing " + std::string(what) + ": " + result.error().message;
    }
    return result;
  }

  Result<void> discover() {
    auto listed = list(r.control, "control oids", [&](std::string_view oid) -> Result<void> {
      auto id = parse_control_oid(oid);
      if (!id) {
        ++summary.errors;
        return {};
      }
      if (limiter.wait(stop).stopped) {
        return cancelled();
      }
      auto ctl = r.control.read(*id);
      if (stop.stop_requested() || (!ctl && ctl.error().kind == ErrorKind::kCancelled)) {
        return cancelled();
      }
      if (!ctl) {
        ++summary.errors;
        return {};
      }
      controls.insert_or_assign(*id, std::move(*ctl));
      return {};
    });
    if (!listed) {
      return listed;
    }
    summary.controls = controls.size();
    std::map<std::uint32_t, std::size_t> order;
    for (std::size_t i = 0; i < r.ingress_ids.size(); ++i) {
      order[r.ingress_ids[i]] = i;
    }
    return list(r.counters, "counter oids", [&](std::string_view oid) -> Result<void> {
      auto parsed = parse_counter_oid(oid);
      if (!parsed) {
        return {};
      }
      const auto& id = parsed->state;
      auto it = controls.find(id.bucket);
      if (it == controls.end()) {
        return {};
      }
      const auto& ctl = it->second;
      auto index = order.find(parsed->ingress);
      if (ctl.reshard_status == kControlStatusDeleted ||
          ctl.reshard_status == kControlStatusPurged || id.shard_version != ctl.shard_version ||
          id.shard >= ctl.num_shards || index == order.end()) {
        return {};
      }
      ++summary.counter_oids;
      auto name = state_oid(id.bucket.tenant, id.bucket.instance, id.shard_version, id.shard);
      auto group = groups.try_emplace(name, id).first;
      group->second.streams.emplace(index->second, oid);
      return {};
    });
  }

  template <class Store>
  Result<void> fill(Cursor& c, Store& store, std::size_t& pages) {
    if (!c.empty() || !c.page.more) {
      return {};
    }
    if (limiter.wait(stop).stopped) {
      return cancelled();
    }
    ++pages;
    auto size = r.config.schedule_page_size;
    auto page = store.read_page(c.oid, c.after(), size > 0 ? static_cast<std::size_t>(size) : 256);
    if (stop.stop_requested()) {
      return cancelled();
    }
    if (!page) {
      return std::unexpected(page.error());
    }
    c.page = std::move(*page);
    c.pos = 0;
    if (c.empty()) {
      c.page.more = false;
    }
    return {};
  }

  Result<void> hint(const StateOid& id, const std::string& key) {
    ++summary.hints;
    bool inserted = false;
    if (!dry_run) {
      auto oid =
          schedule_oid(today, id.bucket.tenant, id.bucket.instance, id.shard_version, id.shard);
      if (!oid) {
        ++summary.errors;
        return {};
      }
      if (limiter.wait(stop).stopped) {
        return cancelled();
      }
      auto result = r.schedule.insert(*oid, {&key, 1});
      if (!result && result.error().kind == ErrorKind::kCancelled) {
        return cancelled();
      }
      inserted = result.has_value();
      if (!inserted) {
        ++summary.errors;
      }
    }
    log({{"ts", timestamp(r.clock.now())},
         {"event", "reconcile_hint"},
         {"dry_run", dry_run},
         {"tenant", id.bucket.tenant},
         {"bucket_instance", id.bucket.instance},
         {"shard_version", id.shard_version},
         {"shard", id.shard},
         {"key_hex", key_to_hex(key)},
         {"day", today},
         {"inserted", inserted}});
    return {};
  }

  Result<void> evaluate(Cursor& state, const StateOid& id, const std::string& key,
                        std::int64_t total) {
    while (true) {
      if (stop.stop_requested()) {
        return cancelled();
      }
      if (auto read = fill(state, r.state, summary.state_pages); !read) {
        return read;
      }
      if (state.empty() || state.front().key > key) {
        break;
      }
      if (state.front().key == key) {
        auto decoded = decode_tiering_state(std::as_bytes(std::span(state.front().value)));
        if (!decoded) {
          ++summary.errors;
          return {};
        }
        if (total <= decoded->last_cnt) {
          return {};
        }
        break;
      }
      ++state.pos;
    }
    return hint(id, key);
  }

  Result<void> repair(const std::string& name, const Group& group) {
    Cursor state{name};
    std::vector<Cursor> streams;
    streams.reserve(group.streams.size());
    for (const auto& [index, oid] : group.streams) {
      streams.push_back(Cursor{oid});
    }
    while (true) {
      if (stop.stop_requested()) {
        return cancelled();
      }
      // Beyond the earliest unfinished page end, a stream may still contribute to the sum.
      std::optional<std::string_view> high;
      for (auto& c : streams) {
        if (auto read = fill(c, r.counters, summary.counter_pages); !read) {
          return read;
        }
        if (c.page.more && (!high || c.after() < *high)) {
          high = c.after();
        }
      }
      while (true) {
        if (stop.stop_requested()) {
          return cancelled();
        }
        const std::string* key = nullptr;
        for (const auto& c : streams) {
          if (!c.empty() && (!key || c.front().key < *key)) {
            key = &c.front().key;
          }
        }
        if (!key && !high) {
          return {};
        }
        if (!key || (high && *key > *high)) {
          break;
        }
        ++summary.keys;
        std::int64_t total = 0;
        bool bad = false;
        for (auto& c : streams) {
          if (!c.empty() && c.front().key == *key) {
            auto value = parse_canonical_int64(c.front().value);
            ++c.pos;
            if (!value || *value > INT64_MAX - total) {
              bad = true;
            } else {
              total += *value;
            }
          }
        }
        if (bad) {
          ++summary.errors;
          continue;
        }
        if (total != 0) {
          if (auto result = evaluate(state, group.id, *key, total); !result) {
            return result;
          }
        }
      }
    }
  }

  Result<void> execute() {
    if (auto result = discover(); !result) {
      return result;
    }
    for (const auto& [name, group] : groups) {
      if (auto result = repair(name, group); !result) {
        if (result.error().kind == ErrorKind::kCancelled) {
          return result;
        }
        ++summary.errors;
      }
    }
    if (stop.stop_requested()) {
      return cancelled();
    }
    return {};
  }
};
}  // namespace

std::expected<ReconcileSummary, ReconcileFailure> Reconciler::run(bool dry_run,
                                                                  std::ostream& output,
                                                                  std::stop_token stop) const {
  auto today =
      day_index(std::chrono::floor<std::chrono::seconds>(clock.now()).time_since_epoch().count(),
                day_seconds);
  if (!today) {
    today.error().message = "failed to compute today day index: " + today.error().message;
    return std::unexpected(ReconcileFailure{today.error(), {}});
  }
  auto rate = config.reconcile_ops_per_sec;
  Scan scan{*this,           dry_run, output,
            std::move(stop), *today,  Limiter(rate > 0 ? static_cast<int>(rate) : 100, clock)};
  if (auto result = scan.execute(); !result) {
    return std::unexpected(ReconcileFailure{result.error(), scan.summary});
  }
  return scan.summary;
}
}  // namespace tiering::agent
