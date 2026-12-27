// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/fake_pools.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tiering/bucket_control.h"
#include "tiering/error.h"
#include "tiering/identity.h"
#include "tiering/rados_names.h"
#include "tiering/store.h"

namespace tiering {

void FakeFaults::set_hook(FakeOp op, Hook hook) {
  std::lock_guard lock(mutex_);
  hooks_[op] = std::move(hook);
}

std::size_t FakeFaults::calls(FakeOp op) const {
  std::lock_guard lock(mutex_);
  return counts_.contains(op) ? counts_.at(op) : 0;
}

Result<FakeAction> FakeFaults::before(const FakeCall& call) {
  if (call.oid.contains('\0')) {
    return fail(ErrorKind::kPermanent, "NUL in object name");
  }
  Hook hook;
  std::size_t number = 0;
  {
    std::lock_guard lock(mutex_);
    number = ++counts_[call.op];
    hook = hooks_[call.op];
  }
  if (hook) {
    return hook(number, call);
  }
  return FakeAction::Proceed;
}

struct FakeData {
  struct Object {
    std::map<std::string, std::string> fields;
    std::uint64_t version = 0;

    std::optional<std::string> get(std::string_view key) const {
      auto it = fields.find(std::string(key));
      if (it == fields.end()) {
        return std::nullopt;
      }
      return it->second;
    }

    bool matches(std::string_view key, std::string_view expected) const {
      auto value = get(key);
      return value ? *value == expected : expected.empty();
    }
  };

  std::mutex mutex;
  std::map<FakePool, std::map<std::string, Object>> pools;
  std::uint64_t version = 0;

  std::vector<std::string> names(FakePool pool) {
    std::lock_guard lock(mutex);
    std::vector<std::string> result;
    for (const auto& [oid, object] : pools[pool]) {
      result.push_back(oid);
    }
    return result;
  }
};

FakePools::FakePools() : data_(std::make_shared<FakeData>()) {}

void FakePools::set(FakePool pool, std::string oid, std::string key, std::string value) {
  std::lock_guard lock(data_->mutex);
  auto& object = data_->pools[pool][std::move(oid)];
  object.fields[std::move(key)] = std::move(value);
  object.version = ++data_->version;
}

std::optional<std::string> FakePools::get(FakePool pool, std::string_view oid,
                                          std::string_view key) const {
  std::lock_guard lock(data_->mutex);
  auto& objects = data_->pools[pool];
  auto it = objects.find(std::string(oid));
  return it == objects.end() ? std::nullopt : it->second.get(key);
}

std::vector<std::string> FakePools::names(FakePool pool) const { return data_->names(pool); }

namespace {
using Object = FakeData::Object;
using View = std::string_view;

template <class Interface, FakePool Pool>
class Store : public FakeStore<Interface> {
 public:
  explicit Store(std::shared_ptr<FakeData> data) : data_(std::move(data)) {}

 protected:
  std::shared_ptr<FakeData> data_;

  template <class T, class F>
  Result<T> query(const FakeCall& call, F read) {
    auto action = this->faults.before(call);
    if (!action) {
      return std::unexpected(action.error());
    }
    if (*action == FakeAction::LoseReply) {
      return fail(ErrorKind::kTransient, "read reply lost");
    }
    std::lock_guard lock(data_->mutex);
    const auto& objects = data_->pools[Pool];
    auto it = objects.find(std::string(call.oid));
    const Object empty;
    return read(it == objects.end() ? empty : it->second);
  }

  template <class F>
  Result<void> write(const FakeCall& call, F update) {
    auto action = this->faults.before(call);
    if (!action) {
      return std::unexpected(action.error());
    }
    std::lock_guard lock(data_->mutex);
    auto& objects = data_->pools[Pool];
    const std::string oid(call.oid);
    auto it = objects.find(oid);
    Object fresh;
    auto& object = it == objects.end() ? fresh : it->second;
    // Each update checks every precondition before mutating a field.
    if (auto result = update(object); !result) {
      return result;
    }
    if (call.op == FakeOp::Remove || call.op == FakeOp::RemoveIfVersion) {
      objects.erase(oid);
    } else if (object.version != 0 || call.op != FakeOp::RemoveKey) {
      object.version = ++data_->version;
      if (it == objects.end()) {
        objects.emplace(oid, std::move(fresh));
      }
    }
    if (*action == FakeAction::LoseReply) {
      return fail(ErrorKind::kUnknownOutcome, "write reply lost");
    }
    return {};
  }
};

template <class Interface, FakePool Pool>
class Listed : public Store<Interface, Pool> {
 public:
  using Store<Interface, Pool>::Store;

  Result<void> list_objects(const ObjectVisitor& visit, std::stop_token stop) override {
    if (stop.stop_requested()) {
      return fail(ErrorKind::kCancelled, "listing stopped");
    }
    auto action = this->faults.before({.op = FakeOp::List, .stop = stop});
    if (!action) {
      return std::unexpected(action.error());
    }
    if (*action == FakeAction::LoseReply) {
      return fail(ErrorKind::kTransient, "listing reply lost");
    }
    for (const auto& oid : this->data_->names(Pool)) {
      if (stop.stop_requested()) {
        break;
      }
      if (auto result = visit(oid); !result) {
        return result;
      }
    }
    if (stop.stop_requested()) {
      return fail(ErrorKind::kCancelled, "listing stopped");
    }
    return {};
  }
};

template <class Interface, FakePool Pool, class P>
class Paged : public Listed<Interface, Pool> {
 public:
  using Listed<Interface, Pool>::Listed;

  Result<P> read_page(View oid, View after, std::size_t max) override {
    return this->template query<P>(
        {.op = FakeOp::Page, .oid = oid, .key = after, .max = max}, [&](const Object& object) {
          P page;
          auto it = object.fields.upper_bound(std::string(after));
          if constexpr (Pool == FakePool::Schedule) {
            page.version = object.version;
            while (it != object.fields.end() && page.keys.size() < max) {
              page.keys.push_back(it++->first);
            }
          } else {
            while (it != object.fields.end() && page.entries.size() < max) {
              page.entries.push_back({it->first, it->second});
              ++it;
            }
          }
          page.more = it != object.fields.end();
          return page;
        });
  }

  Result<void> remove_object(View oid) override {
    return this->write({FakeOp::Remove, oid}, [](Object&) { return Result<void>{}; });
  }
};

template <class Interface, FakePool Pool>
class Values : public Paged<Interface, Pool, Page<KeyValue>> {
 public:
  using Paged<Interface, Pool, Page<KeyValue>>::Paged;

  Result<void> compare_and_delete(View oid, View key, View expected) override {
    if (expected.empty()) {
      return fail(ErrorKind::kInvalid, "empty delete comparison");
    }
    return this->write({FakeOp::Delete, oid, key, expected}, [&](Object& object) -> Result<void> {
      if (!object.version) {
        return fail(ErrorKind::kNotFound, "missing object");
      }
      if (!object.matches(key, expected)) {
        return fail(ErrorKind::kConflict, "value changed");
      }
      object.fields.erase(std::string(key));
      return {};
    });
  }
};

class State final : public Values<StateStore, FakePool::State> {
 public:
  using Values::Values;

  Result<std::optional<std::string>> read(View oid, View key) override {
    return query<std::optional<std::string>>({FakeOp::Read, oid, key},
                                             [&](const Object& object) { return object.get(key); });
  }

  Result<void> compare_and_swap(View oid, View key, View expected, View desired) override {
    if (desired.empty()) {
      return fail(ErrorKind::kInvalid, "empty desired state");
    }
    return write({FakeOp::Swap, oid, key, expected, desired}, [&](Object& object) -> Result<void> {
      if (!object.version && !expected.empty()) {
        return fail(ErrorKind::kNotFound, "missing object");
      }
      if (!object.matches(key, expected)) {
        return fail(ErrorKind::kConflict, "state changed");
      }
      object.fields[std::string(key)] = desired;
      return {};
    });
  }
};

class Counter final : public Values<CounterStore, FakePool::Counter> {
 public:
  using Values::Values;
  using Fields = std::map<std::string, std::string>;

  std::vector<Result<void>> compare_and_delete_each(std::span<const Deletion> items,
                                                    View key) override {
    std::vector<Result<void>> results;
    results.reserve(items.size());
    for (const auto& item : items) {
      results.push_back(compare_and_delete(item.oid, key, item.expected));
    }
    return results;
  }

  std::vector<ReadResult> read_each(std::span<const std::string> oids, View key) override {
    std::vector<ReadResult> results;
    results.reserve(oids.size());
    const std::string name(key);
    for (const auto& oid : oids) {
      auto fields = read(oid, {&name, 1});
      if (!fields) {
        results.emplace_back(std::unexpected(fields.error()));
      } else if (fields->empty()) {
        results.emplace_back(std::nullopt);
      } else {
        results.emplace_back(std::move(fields->begin()->second));
      }
    }
    return results;
  }

  Result<Fields> read(View oid, std::span<const std::string> keys) override {
    if (oid.contains('\0')) {
      return fail(ErrorKind::kPermanent, "NUL in object name");
    }
    if (keys.empty()) {
      return Fields{};
    }
    return query<Fields>({.op = FakeOp::Read, .oid = oid, .keys = keys}, [&](const Object& object) {
      Fields fields;
      for (const auto& key : keys) {
        if (auto value = object.get(key)) {
          fields.emplace(key, *value);
        }
      }
      return fields;
    });
  }

  Result<void> compare_and_swap(View oid, std::span<const Update> updates) override {
    if (updates.empty()) {
      return fail(ErrorKind::kInvalid, "no updates");
    }
    return write({.op = FakeOp::Swap, .oid = oid, .updates = updates},
                 [&](Object& object) -> Result<void> {
                   for (const auto& update : updates) {
                     if (!object.matches(update.key, update.expected)) {
                       return fail(ErrorKind::kConflict, "counter changed");
                     }
                   }
                   for (const auto& update : updates) {
                     object.fields[update.key] = std::to_string(update.total);
                   }
                   return {};
                 });
  }
};

class Schedule final : public Paged<ScheduleStore, FakePool::Schedule, VersionedKeyPage> {
 public:
  using Paged::Paged;

  Result<bool> has_key(View oid, View key) override {
    return query<bool>({FakeOp::HasKey, oid, key}, [&](const Object& object) {
      return object.fields.contains(std::string(key));
    });
  }

  Result<void> insert(View oid, std::span<const std::string> keys) override {
    if (oid.contains('\0')) {
      return fail(ErrorKind::kPermanent, "NUL in object name");
    }
    if (keys.empty()) {
      return {};
    }
    return write({.op = FakeOp::Insert, .oid = oid, .keys = keys}, [&](Object& object) {
      for (const auto& key : keys) {
        object.fields.try_emplace(key, "1");
      }
      return Result<void>{};
    });
  }

  Result<void> remove_key(View oid, View key) override {
    return write({FakeOp::RemoveKey, oid, key}, [&](Object& object) {
      object.fields.erase(std::string(key));
      return Result<void>{};
    });
  }

  Result<void> remove_object_if_version(View oid, std::uint64_t version) override {
    if (version == 0) {
      return fail(ErrorKind::kInvalid, "missing schedule version");
    }
    return write({.op = FakeOp::RemoveIfVersion, .oid = oid, .version = version},
                 [&](Object& object) -> Result<void> {
                   if (object.version && version != object.version) {
                     return fail(ErrorKind::kConflict, "schedule changed");
                   }
                   return {};
                 });
  }
};

class Control final : public Listed<ControlStore, FakePool::Control> {
 public:
  using Listed::Listed;

  Result<BucketControl> read(const BucketId& bucket) override {
    return query<BucketControl>({FakeOp::Read, control_oid(bucket.tenant, bucket.instance)},
                                [](const Object& object) -> Result<BucketControl> {
                                  if (!object.version) {
                                    return fail(ErrorKind::kNotFound, "missing control record");
                                  }
                                  return parse_bucket_control(object.fields);
                                });
  }

  Result<void> create(const BucketId& bucket, const BucketControl& control) override {
    auto fields = format_bucket_control(control);
    if (!fields) {
      return std::unexpected(fields.error());
    }
    return write({.op = FakeOp::Create,
                  .oid = control_oid(bucket.tenant, bucket.instance),
                  .control = &control},
                 [&](Object& object) -> Result<void> {
                   if (object.version) {
                     return fail(ErrorKind::kConflict, "control record exists");
                   }
                   object.fields = std::move(*fields);
                   return {};
                 });
  }

  Result<void> rename(const BucketId& bucket, View name) override {
    return write(
        {.op = FakeOp::Rename, .oid = control_oid(bucket.tenant, bucket.instance), .desired = name},
        [&](Object& object) -> Result<void> {
          if (!object.version) {
            return fail(ErrorKind::kNotFound, "missing control record");
          }
          object.fields[std::string(kControlKeyBucketName)] = name;
          return {};
        });
  }

  Result<void> mark_deleted(const BucketId& bucket, std::int64_t day) override {
    if (day < 0) {
      return fail(ErrorKind::kInvalid, "negative deletion day");
    }
    return mark(bucket, FakeOp::MarkDeleted, kControlStatusActive, kControlStatusDeleted, day);
  }

  Result<void> mark_purged(const BucketId& bucket) override {
    return mark(bucket, FakeOp::MarkPurged, kControlStatusDeleted, kControlStatusPurged, 0);
  }

 private:
  Result<void> mark(const BucketId& bucket, FakeOp op, View from, View to, std::int64_t day) {
    return write({.op = op, .oid = control_oid(bucket.tenant, bucket.instance), .day = day},
                 [&](Object& object) -> Result<void> {
                   if (!object.version) {
                     return fail(ErrorKind::kNotFound, "missing control record");
                   }
                   if (!object.matches(kControlKeyReshardStatus, from)) {
                     return fail(ErrorKind::kConflict, "unexpected control status");
                   }
                   if (op == FakeOp::MarkDeleted) {
                     object.fields[std::string(kControlKeyDeletedDay)] = std::to_string(day);
                   }
                   object.fields[std::string(kControlKeyReshardStatus)] = to;
                   return {};
                 });
  }
};

class Mode final : public Store<ModeStore, FakePool::Mode> {
 public:
  using Store::Store;

  Result<std::int64_t> read_day_seconds() override {
    return query<std::int64_t>(
        {FakeOp::Read, kModeOid}, [](const Object& object) -> Result<std::int64_t> {
          if (!object.version) {
            return kDefaultDaySeconds;
          }
          return parse_day_seconds(object.get(kModeKeyDaySeconds).value_or(""));
        });
  }

  Result<void> write_day_seconds(std::int64_t seconds) override {
    if (seconds < kMinDaySeconds || seconds > kMaxDaySeconds) {
      return fail(ErrorKind::kInvalid, "invalid day length");
    }
    return write({.op = FakeOp::WriteDaySeconds, .oid = kModeOid, .day = seconds},
                 [&](Object& object) -> Result<void> {
                   object.fields[std::string(kModeKeyDaySeconds)] = std::to_string(seconds);
                   return {};
                 });
  }
};
}  // namespace

std::unique_ptr<FakeStore<StateStore>> FakePools::state() { return std::make_unique<State>(data_); }

std::unique_ptr<FakeStore<ScheduleStore>> FakePools::schedule() {
  return std::make_unique<Schedule>(data_);
}

std::unique_ptr<FakeStore<CounterStore>> FakePools::counter() {
  return std::make_unique<Counter>(data_);
}

std::unique_ptr<FakeStore<ControlStore>> FakePools::control() {
  return std::make_unique<Control>(data_);
}

std::unique_ptr<FakeStore<ModeStore>> FakePools::mode() { return std::make_unique<Mode>(data_); }

}  // namespace tiering
