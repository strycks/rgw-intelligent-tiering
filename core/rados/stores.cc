// SPDX-License-Identifier: LGPL-2.1-or-later
#include <rados/librados.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <map>
#include <memory>
#include <optional>
#include <rados/librados.hpp>
#include <set>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "tiering/bucket_control.h"
#include "tiering/error.h"
#include "tiering/identity.h"
#include "tiering/rados_cluster.h"
#include "tiering/rados_names.h"
#include "tiering/store.h"
#include "tiering/store_error.h"

namespace tiering {
namespace {
using View = std::string_view;
using Fields = std::map<std::string, std::string>;
using Buffers = std::map<std::string, librados::bufferlist>;
using Write = librados::ObjectWriteOperation;

librados::bufferlist bytes(View value) {
  librados::bufferlist result;
  if (!value.empty()) {
    result.append(std::string(value));
  }
  return result;
}

void set(Write& op, const Fields& fields) {
  Buffers values;
  for (const auto& [key, value] : fields) {
    values.emplace(key, bytes(value));
  }
  op.omap_set(values);
}

// The C++ equivalent of omap_cmp2 encodes the string and bufferlist lengths.
void compare(Write& op, View key, View expected, int& result) {
  op.omap_cmp({{std::string(key), {bytes(expected), LIBRADOS_CMPXATTR_OP_EQ}}}, &result);
}

struct Context {
  std::shared_ptr<librados::Rados> cluster;
  librados::IoCtx io;

  Result<Fields> read(View oid, const std::set<std::string>& keys) {
    librados::ObjectReadOperation op;
    Buffers values;
    int status = 0;
    op.omap_get_vals_by_keys(keys, &values, &status);
    return fetch(oid, op, values, status);
  }

  Result<Fields> fetch(View oid, librados::ObjectReadOperation& op, Buffers& values,
                       const int& status) {
    if (oid.contains('\0')) {
      return fail(ErrorKind::kPermanent, "NUL in object name");
    }
    const int rc = io.operate(std::string(oid), &op, nullptr);
    const int code = rc < 0 ? -rc : -status;
    if (code > 0) {
      return fail(read_error_kind(code), "read " + std::string(oid), code);
    }
    Fields fields;
    for (const auto& [key, value] : values) {
      fields.emplace(key, value.to_str());
    }
    return fields;
  }

  Result<void> write(View oid, Write& op, std::span<const int> comparisons = {},
                     bool exclusive = false) {
    if (oid.contains('\0')) {
      return fail(ErrorKind::kPermanent, "NUL in object name");
    }
    const int code = write_errno(io.operate(std::string(oid), &op), comparisons);
    if (code != 0) {
      auto kind = comparisons.empty() ? write_error_kind(code) : compare_error_kind(code);
      // Exclusive create uses EEXIST to signal an already-present control record.
      if (exclusive && code == EEXIST) {
        kind = ErrorKind::kConflict;
      }
      return fail(kind, "write " + std::string(oid), code);
    }
    return {};
  }
};

Result<void> ignore_missing(Result<void> result) {
  if (!result && result.error().kind == ErrorKind::kNotFound) {
    return {};
  }
  return result;
}

template <class Interface>
class Listed : public Interface {
 public:
  explicit Listed(Context context) : ctx_(std::move(context)) {}

  Result<void> list_objects(const ObjectVisitor& visit, std::stop_token stop) override {
    if (stop.stop_requested()) {
      return fail(ErrorKind::kCancelled, "listing stopped");
    }
    auto& io = ctx_.io;
    std::optional cursor(io.object_list_begin());
    const auto end = io.object_list_end();
    while (!stop.stop_requested()) {
      if (io.object_list_is_end(*cursor)) {
        return {};
      }
      std::vector<librados::ObjectItem> items;
      librados::ObjectCursor next;
      int rc = io.object_list(*cursor, end, 256, {}, &items, &next);
      if (rc < 0) {
        return fail(read_error_kind(-rc), "list objects", -rc);
      }
      for (const auto& item : items) {
        if (stop.stop_requested()) {
          break;
        }
        if (auto result = visit(item.oid); !result) {
          return result;
        }
      }
      // Ceph 21 cursor assignment leaks the previous position. Reconstruct it instead.
      cursor.emplace(next);
    }
    return fail(ErrorKind::kCancelled, "listing stopped");
  }

 protected:
  Context ctx_;
};

template <class Interface, class P>
class Paged : public Listed<Interface> {
 public:
  using Listed<Interface>::Listed;

  Result<P> read_page(View oid, View after, std::size_t max) override {
    P page;
    Buffers values;
    librados::ObjectReadOperation op;
    int status = 0;
    op.omap_get_vals2(std::string(after), std::max<std::size_t>(1, max), &values, &page.more,
                      &status);
    auto fields = this->ctx_.fetch(oid, op, values, status);
    if (!fields) {
      // A missing schedule, state, or counter object reads as an empty page so callers do not
      // have to special-case ENOENT while scanning.
      if (fields.error().kind == ErrorKind::kNotFound) {
        return P{};
      }
      return std::unexpected(fields.error());
    }
    if constexpr (std::is_same_v<P, VersionedKeyPage>) {
      // Read before another operation on the same context replaces the observed version.
      page.version = this->ctx_.io.get_last_version();
    }
    for (auto& [key, value] : *fields) {
      if (max == 0) {
        page.more = true;
        break;
      }
      if constexpr (std::is_same_v<P, VersionedKeyPage>) {
        page.keys.push_back(key);
      } else {
        page.entries.push_back({key, std::move(value)});
      }
    }
    return page;
  }

  Result<void> remove_object(View oid) override {
    Write op;
    op.remove();
    return ignore_missing(this->ctx_.write(oid, op));
  }
};

template <class Interface>
class Values : public Paged<Interface, Page<KeyValue>> {
 public:
  using Paged<Interface, Page<KeyValue>>::Paged;

  Result<void> compare_and_delete(View oid, View key, View expected) override {
    if (expected.empty()) {
      return fail(ErrorKind::kInvalid, "empty delete comparison");
    }
    Write op;
    int status = 0;
    op.assert_exists();
    compare(op, key, expected, status);
    op.omap_rm_keys({std::string(key)});
    return this->ctx_.write(oid, op, {&status, 1});
  }
};

class State final : public Values<StateStore> {
 public:
  using Values::Values;

  Result<std::optional<std::string>> read(View oid, View key) override {
    auto fields = ctx_.read(oid, {std::string(key)});
    if (!fields && fields.error().kind != ErrorKind::kNotFound) {
      return std::unexpected(fields.error());
    }
    if (!fields || fields->empty()) {
      return std::nullopt;
    }
    return std::optional<std::string>(fields->begin()->second);
  }

  Result<void> compare_and_swap(View oid, View key, View expected, View desired) override {
    if (desired.empty()) {
      return fail(ErrorKind::kInvalid, "empty desired state");
    }
    Write op;
    int status = 0;
    if (expected.empty()) {
      // Initial insert may need to create the object; updates require it to still exist so a
      // deleted object fails with kNotFound rather than being recreated.
      op.create(false);
    } else {
      op.assert_exists();
    }
    compare(op, key, expected, status);
    set(op, {{std::string(key), std::string(desired)}});
    return ctx_.write(oid, op, {&status, 1});
  }
};

// librados writes into the slot until completion. Drain even on exceptional exit.
template <class Operation>
struct CounterSlot {
  std::conditional_t<std::is_same_v<Operation, Write>, std::nullptr_t, Buffers> values{};
  int status = 0;
  Operation op;

  struct Release {
    void operator()(librados::AioCompletion* completion) const { completion->release(); }
  };

  std::unique_ptr<librados::AioCompletion, Release> completion;
  int submitted = -EINVAL;

  CounterSlot() = default;
  CounterSlot(const CounterSlot&) = delete;
  CounterSlot& operator=(const CounterSlot&) = delete;
  CounterSlot(CounterSlot&&) = delete;
  CounterSlot& operator=(CounterSlot&&) = delete;

  ~CounterSlot() { wait(); }

  void wait() {
    if (submitted == 0 && completion) {
      completion->wait_for_complete();
      submitted = completion->get_return_value();
      completion.reset();
    }
  }

  CounterStore::ReadResult finish(const std::string& oid) {
    wait();
    const int code = submitted < 0 ? -submitted : -status;
    if (code > 0 && code != ENOENT) {
      return fail(read_error_kind(code), "read " + oid, code);
    }
    if (code == ENOENT || values.empty()) {
      return std::nullopt;
    }
    return values.begin()->second.to_str();
  }
};

class Counter final : public Values<CounterStore> {
 public:
  using Values::Values;

  std::vector<Result<void>> compare_and_delete_each(std::span<const Deletion> items,
                                                    View key) override {
    std::vector<CounterSlot<Write>> slots(items.size());
    std::vector<Result<void>> results(items.size());
    // Submit every compare-and-delete first so RADOS executes them in parallel, then wait for all
    // completions before returning results in input order.
    for (std::size_t i = 0; i < items.size(); ++i) {
      const auto& [oid, expected] = items[i];
      if (expected.empty()) {
        results[i] = fail(ErrorKind::kInvalid, "empty delete comparison");
        continue;
      }
      if (oid.contains('\0')) {
        results[i] = fail(ErrorKind::kPermanent, "NUL in object name");
        continue;
      }
      auto& slot = slots[i];
      slot.op.assert_exists();
      compare(slot.op, key, expected, slot.status);
      slot.op.omap_rm_keys({std::string(key)});
      slot.completion.reset(librados::Rados::aio_create_completion());
      slot.submitted = ctx_.io.aio_operate(oid, slot.completion.get(), &slot.op);
    }

    for (std::size_t i = 0; i < items.size(); ++i) {
      if (results[i]) {
        auto& slot = slots[i];
        slot.wait();
        const int code = write_errno(slot.submitted, {&slot.status, 1});
        if (code != 0) {
          results[i] = fail(compare_error_kind(code), "write " + items[i].oid, code);
        }
      }
    }
    return results;
  }

  std::vector<ReadResult> read_each(std::span<const std::string> oids, View key) override {
    std::vector<CounterSlot<librados::ObjectReadOperation>> slots(oids.size());
    const std::set<std::string> keys{std::string(key)};
    // Submit every read first so RADOS executes them in parallel.
    for (std::size_t i = 0; i < oids.size(); ++i) {
      if (oids[i].contains('\0')) {
        continue;
      }
      auto& slot = slots[i];
      slot.op.omap_get_vals_by_keys(keys, &slot.values, &slot.status);
      slot.completion.reset(librados::Rados::aio_create_completion());
      slot.submitted = ctx_.io.aio_operate(oids[i], slot.completion.get(), &slot.op, 0, nullptr);
    }
    std::vector<ReadResult> results;
    results.reserve(oids.size());
    for (std::size_t i = 0; i < oids.size(); ++i) {
      results.push_back(slots[i].finish(oids[i]));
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
    auto fields = ctx_.read(oid, {keys.begin(), keys.end()});
    if (!fields && fields.error().kind == ErrorKind::kNotFound) {
      return Fields{};
    }
    return fields;
  }

  Result<void> compare_and_swap(View oid, std::span<const Update> updates) override {
    if (updates.empty()) {
      return fail(ErrorKind::kInvalid, "no updates");
    }
    Write op;
    op.create(false);
    Fields fields;
    std::vector<int> statuses(updates.size());
    for (std::size_t i = 0; i < updates.size(); ++i) {
      const auto& update = updates[i];
      compare(op, update.key, update.expected, statuses[i]);
      fields[update.key] = std::to_string(update.total);
    }
    set(op, fields);
    return ctx_.write(oid, op, statuses);
  }
};

class Schedule final : public Paged<ScheduleStore, VersionedKeyPage> {
 public:
  using Paged::Paged;

  Result<bool> has_key(View oid, View key) override {
    auto fields = ctx_.read(oid, {std::string(key)});
    if (!fields && fields.error().kind != ErrorKind::kNotFound) {
      return std::unexpected(fields.error());
    }
    return fields && !fields->empty();
  }

  Result<void> insert(View oid, std::span<const std::string> keys) override {
    if (oid.contains('\0')) {
      return fail(ErrorKind::kPermanent, "NUL in object name");
    }
    if (keys.empty()) {
      return {};
    }
    Write op;
    op.create(false);
    Fields fields;
    for (const auto& key : keys) {
      fields.emplace(key, "1");
    }
    set(op, fields);
    return ctx_.write(oid, op);
  }

  Result<void> remove_key(View oid, View key) override {
    Write op;
    op.assert_exists();
    op.omap_rm_keys({std::string(key)});
    return ignore_missing(ctx_.write(oid, op));
  }

  Result<void> remove_object_if_version(View oid, std::uint64_t version) override {
    if (version == 0) {
      return fail(ErrorKind::kInvalid, "missing schedule version");
    }
    Write op;
    op.assert_version(version);
    op.remove();
    auto result = ctx_.write(oid, op);
    if (result || !result.error().code) {
      return result;
    }
    // RADOS reports EOVERFLOW both for version mismatch and missing objects at version 0; stat
    // resolves the ambiguity.
    return classify_remove_if_version(result.error().code, [&] {
      std::uint64_t size = 0;
      return -ctx_.io.stat(std::string(oid), &size, nullptr);
    });
  }
};

std::string oid_for(const BucketId& bucket) { return control_oid(bucket.tenant, bucket.instance); }

class Control final : public Listed<ControlStore> {
 public:
  using Listed::Listed;

  Result<BucketControl> read(const BucketId& bucket) override {
    const std::set<std::string> keys(kControlFields.begin(), kControlFields.end());
    auto fields = ctx_.read(oid_for(bucket), keys);
    if (!fields) {
      return std::unexpected(fields.error());
    }
    return parse_bucket_control(*fields);
  }

  Result<void> create(const BucketId& bucket, const BucketControl& control) override {
    auto fields = format_bucket_control(control);
    if (!fields) {
      return std::unexpected(fields.error());
    }
    Write op;
    op.create(true);
    set(op, *fields);
    return ctx_.write(oid_for(bucket), op, {}, true);
  }

  Result<void> rename(const BucketId& bucket, View name) override {
    Write op;
    op.assert_exists();
    set(op, {{std::string(kControlKeyBucketName), std::string(name)}});
    return ctx_.write(oid_for(bucket), op);
  }

  Result<void> mark_deleted(const BucketId& bucket, std::int64_t day) override {
    if (day < 0) {
      return fail(ErrorKind::kInvalid, "negative deletion day");
    }
    return mark(bucket, kControlStatusActive, kControlStatusDeleted, day);
  }

  Result<void> mark_purged(const BucketId& bucket) override {
    return mark(bucket, kControlStatusDeleted, kControlStatusPurged, std::nullopt);
  }

 private:
  Result<void> mark(const BucketId& bucket, View from, View to, std::optional<std::int64_t> day) {
    Write op;
    int status = 0;
    op.assert_exists();
    compare(op, kControlKeyReshardStatus, from, status);
    Fields fields{{std::string(kControlKeyReshardStatus), std::string(to)}};
    if (day) {
      fields.emplace(kControlKeyDeletedDay, std::to_string(*day));
    }
    set(op, fields);
    return ctx_.write(oid_for(bucket), op, {&status, 1});
  }
};

class Mode final : public ModeStore {
 public:
  explicit Mode(Context context) : ctx_(std::move(context)) {}

  Result<std::int64_t> read_day_seconds() override {
    auto fields = ctx_.read(kModeOid, {std::string(kModeKeyDaySeconds)});
    if (!fields) {
      if (fields.error().kind == ErrorKind::kNotFound) {
        return kDefaultDaySeconds;
      }
      return std::unexpected(fields.error());
    }
    return parse_day_seconds((*fields)[std::string(kModeKeyDaySeconds)]);
  }

  Result<void> write_day_seconds(std::int64_t seconds) override {
    if (seconds < kMinDaySeconds || seconds > kMaxDaySeconds) {
      return fail(ErrorKind::kInvalid, "invalid day length");
    }
    Write op;
    set(op, {{std::string(kModeKeyDaySeconds), std::to_string(seconds)}});
    return ctx_.write(kModeOid, op);
  }

 private:
  Context ctx_;
};
}  // namespace

struct RadosCluster::Connection {
  std::shared_ptr<librados::Rados> cluster = std::make_shared<librados::Rados>();
  RadosOptions options;

  template <class Interface, class Implementation>
  Result<std::unique_ptr<Interface>> open(const std::string& pool,
                                          std::optional<std::int64_t> seconds) {
    Context context{cluster, {}};
    if (seconds && (*seconds < kMinDaySeconds || *seconds > kMaxDaySeconds)) {
      return fail(ErrorKind::kInvalid, "invalid day length");
    }
    const int rc = cluster->ioctx_create(pool.c_str(), context.io);
    if (rc < 0) {
      return fail(read_error_kind(-rc), "open " + pool, -rc);
    }
    if (seconds) {
      context.io.set_namespace(effective_namespace(options.base_namespace, *seconds));
    }
    return std::make_unique<Implementation>(std::move(context));
  }
};

Result<RadosCluster> RadosCluster::connect(const RadosOptions& options) {
  if (auto valid = validate_base_namespace(options.base_namespace); !valid) {
    return std::unexpected(valid.error());
  }
  RadosCluster result;
  result.connection_ = std::make_shared<Connection>();
  result.connection_->options = options;
  auto& cluster = *result.connection_->cluster;
  int rc = options.identity.empty()
               ? cluster.init(nullptr)
               : cluster.init2(options.identity.c_str(), options.cluster.c_str(), 0);
  if (rc >= 0) {
    rc = cluster.conf_read_file(options.conf.empty() ? nullptr : options.conf.c_str());
  }
  if (rc >= 0 && !options.keyring.empty()) {
    rc = cluster.conf_set("keyring", options.keyring.c_str());
  }
  // Apply timeouts before connect() so even early monitor/OSD operations inherit them.
  if (rc >= 0 && options.osd_timeout_seconds > 0) {
    rc = cluster.conf_set("rados_osd_op_timeout",
                          std::to_string(options.osd_timeout_seconds).c_str());
  }
  if (rc >= 0 && options.mon_timeout_seconds > 0) {
    rc = cluster.conf_set("rados_mon_op_timeout",
                          std::to_string(options.mon_timeout_seconds).c_str());
  }
  if (rc >= 0) {
    rc = cluster.connect();
  }
  if (rc < 0) {
    return fail(read_error_kind(-rc), "connect to RADOS", -rc);
  }
  return result;
}

Result<std::unique_ptr<StateStore>> RadosCluster::state(std::int64_t seconds) const {
  return connection_->open<StateStore, State>(connection_->options.state_pool, seconds);
}

Result<std::unique_ptr<CounterStore>> RadosCluster::counter(std::int64_t seconds) const {
  return connection_->open<CounterStore, Counter>(connection_->options.counter_pool, seconds);
}

Result<std::unique_ptr<ScheduleStore>> RadosCluster::schedule(std::int64_t seconds) const {
  return connection_->open<ScheduleStore, Schedule>(connection_->options.schedule_pool, seconds);
}

Result<std::unique_ptr<ControlStore>> RadosCluster::control(std::int64_t seconds) const {
  return connection_->open<ControlStore, Control>(connection_->options.control_pool, seconds);
}

Result<std::unique_ptr<ModeStore>> RadosCluster::mode() const {
  return connection_->open<ModeStore, Mode>(connection_->options.state_pool, std::nullopt);
}
}  // namespace tiering
