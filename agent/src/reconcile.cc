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
#include "tiering/agent/schedule_oid.h"
#include "tiering/bucket_control.h"
#include "tiering/error.h"
#include "tiering/go_json.h"
#include "tiering/identity.h"
#include "tiering/policy.h"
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

struct DueBucket {
  std::int64_t deleted_day;
  std::vector<std::string> schedule{};
  std::vector<std::string> counters{};
  std::vector<std::string> state{};
};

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

  std::map<BucketId, DueBucket> due{};

  void log(GoJson::Object fields) {
    if (auto line = go_json_dump(GoJson::object(std::move(fields)))) {
      output << *line << '\n';
    }
  }

  Result<void> list(ObjectLister& pool, std::string_view what, const ObjectVisitor& visit) {
    // Charge one token before opening the iterator and one more per 1000 visited object names.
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
    // Unparseable control names and non-cancellation read failures are counted and skipped;
    // cancellation aborts the scan.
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

    for (const auto& [id, ctl] : controls) {
      if (stop.stop_requested()) {
        return cancelled();
      }
      if (ctl.reshard_status == kControlStatusPurged) {
        ++summary.deleted_buckets;
      } else if (ctl.reshard_status == kControlStatusDeleted) {
        ++summary.deleted_buckets;
        if (!ctl.deleted_day) {
          ++summary.errors;
          continue;
        }
        auto day = add_days(*ctl.deleted_day, r.config.gc_after_days);
        if (!day) {
          ++summary.errors;
        } else if (today >= *day) {
          due.emplace(id, DueBucket{*ctl.deleted_day});
        }
      }
    }
    summary.purge_due_buckets = due.size();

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
      // Purge includes old shard layouts and retired ingress IDs.
      if (auto found = due.find(id.bucket); found != due.end()) {
        found->second.counters.emplace_back(oid);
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
      // Guard against a store reporting more=true with an empty page so callers never spin.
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
        // Insert a hint only on a positive delta; a lower total can reflect partial GC.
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
        // Consume every stream matching `*key` even if one value fails so the merge stays aligned.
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

  template <class Store>
  Result<void> remove_all(Store& pool, const std::vector<std::string>& names) {
    for (const auto& oid : names) {
      if (limiter.wait(stop).stopped) {
        return cancelled();
      }
      auto result = pool.remove_object(oid);
      if (!result && result.error().kind == ErrorKind::kCancelled) {
        return cancelled();
      }
      if (result) {
        ++summary.removed_oids;
      } else {
        ++summary.errors;
      }
    }
    return {};
  }

  Result<void> purge_bucket(const BucketId& id, const DueBucket& bucket) {
    const auto errors = summary.errors;
    const auto removed = summary.removed_oids;
    bool purged = false;
    if (!dry_run) {
      // Remove schedule, counter, then state objects before marking PURGED. The DELETED control
      // record stays the durable retry marker until mark_purged succeeds.
      if (auto result = remove_all(r.schedule, bucket.schedule); !result) {
        return result;
      }
      if (auto result = remove_all(r.counters, bucket.counters); !result) {
        return result;
      }
      if (auto result = remove_all(r.state, bucket.state); !result) {
        return result;
      }
      // Leave DELETED on any failure so the next pass can finish this bucket.
      if (summary.errors == errors) {
        if (limiter.wait(stop).stopped) {
          return cancelled();
        }
        auto result = r.control.mark_purged(id);
        if (!result && result.error().kind == ErrorKind::kCancelled) {
          return cancelled();
        }
        purged = result.has_value();
        if (purged) {
          ++summary.purged_buckets;
        } else {
          ++summary.errors;
        }
      }
    }
    log({{"ts", timestamp(r.clock.now())},
         {"event", "reconcile_purge"},
         {"dry_run", dry_run},
         {"tenant", id.tenant},
         {"bucket_instance", id.instance},
         {"deleted_day", bucket.deleted_day},
         {"state_oids", bucket.state.size()},
         {"counter_oids", bucket.counters.size()},
         {"schedule_oids", bucket.schedule.size()},
         {"removed", summary.removed_oids - removed},
         {"errors", summary.errors - errors},
         {"purged", purged}});
    return {};
  }

  Result<void> purge() {
    auto states = list(r.state, "state oids for purge", [&](std::string_view oid) -> Result<void> {
      if (auto parsed = parse_state_oid(oid)) {
        if (auto it = due.find(parsed->bucket); it != due.end()) {
          it->second.state.emplace_back(oid);
        }
      }
      return {};
    });
    if (!states) {
      return states;
    }
    auto schedules =
        list(r.schedule, "schedule oids for purge", [&](std::string_view oid) -> Result<void> {
          if (auto parsed = parse_schedule_oid(oid)) {
            if (auto it = due.find(parsed->bucket); it != due.end()) {
              it->second.schedule.emplace_back(oid);
            }
          }
          return {};
        });
    if (!schedules) {
      return schedules;
    }
    for (const auto& [id, bucket] : due) {
      if (stop.stop_requested()) {
        return cancelled();
      }
      if (auto result = purge_bucket(id, bucket); !result) {
        return result;
      }
    }
    return {};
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
        // Independent groups can still be repaired.
        ++summary.errors;
      }
    }
    if (!due.empty()) {
      if (auto result = purge(); !result) {
        return result;
      }
    }
    if (stop.stop_requested()) {
      return cancelled();
    }
    if (auto line = summary.line()) {
      output << *line;
    }
    return {};
  }
};
}  // namespace

Result<std::string> ReconcileSummary::line() const {
  auto line = go_json_dump(GoJson::object({{"event", "reconcile_summary"},
                                           {"controls", controls},
                                           {"counter_oids", counter_oids},
                                           {"keys", keys},
                                           {"hints", hints},
                                           {"errors", errors},
                                           {"deleted_buckets", deleted_buckets},
                                           {"purge_due_buckets", purge_due_buckets},
                                           {"purged_buckets", purged_buckets},
                                           {"removed_oids", removed_oids},
                                           {"counter_pages", counter_pages},
                                           {"state_pages", state_pages}}));
  if (line) {
    line->push_back('\n');
  }
  return line;
}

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
