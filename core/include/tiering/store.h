// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include "tiering/bucket_control.h"
#include "tiering/error.h"
#include "tiering/identity.h"

// One interface per RADOS pool, shared by ingress and agent so that both can run against one fake.
//
// Rules that hold for every method unless it says otherwise:
// - Keys and values are raw bytes in std::string.
// - Each call is one RADOS operation. It applies completely or not at all.
// - A missing object reads as empty; removing a missing object succeeds.
// - In a compare, an empty `expected` matches a key that is absent or has an empty value, because
//   RADOS does not tell them apart. No component stores empty values, so for valid data it means
//   "absent".
// - A write that timed out reports kUnknownOutcome, never kTransient.
// - Calls block for at most the configured RADOS timeout. Callers check their stop token in
//   between.
// - An instance belongs to one thread, because librados keeps the last read version per I/O
//   context.
namespace tiering {

struct KeyValue {
  std::string key;
  std::string value;

  bool operator==(const KeyValue&) const = default;
};

template <typename Entry>
struct Page {
  std::vector<Entry> entries;  // In key order.
  bool more = false;
};

struct VersionedKeyPage {
  std::vector<std::string> keys;
  bool more = false;
  std::uint64_t version = 0;  // Object version seen by the same read; 0 when the object is missing.
};

// Returning an error stops the listing, and the listing returns that error.
using ObjectVisitor = std::function<Result<void>(std::string_view oid)>;

class ObjectLister {
 public:
  virtual ~ObjectLister() = default;

  // Visits every object of the pool in the effective namespace, in no useful order. Returns
  // kCancelled if a stop is requested on the way.
  virtual Result<void> list_objects(const ObjectVisitor& visit, std::stop_token stop) = 0;
};

class StateStore : public ObjectLister {
 public:
  virtual Result<std::optional<std::string>> read(std::string_view oid, std::string_view key) = 0;
  virtual Result<Page<KeyValue>> read_page(std::string_view oid, std::string_view start_after,
                                           std::size_t max) = 0;

  // An empty `expected` also creates the object if needed. A different stored value gives
  // kConflict; a missing object with a non-empty `expected` gives kNotFound. `desired` must not be
  // empty.
  virtual Result<void> compare_and_swap(std::string_view oid, std::string_view key,
                                        std::string_view expected, std::string_view desired) = 0;
  // `expected` must not be empty. Fails like compare_and_swap.
  virtual Result<void> compare_and_delete(std::string_view oid, std::string_view key,
                                          std::string_view expected) = 0;
  virtual Result<void> remove_object(std::string_view oid) = 0;
};

class ScheduleStore : public ObjectLister {
 public:
  virtual Result<VersionedKeyPage> read_page(std::string_view oid, std::string_view start_after,
                                             std::size_t max) = 0;
  virtual Result<bool> has_key(std::string_view oid, std::string_view key) = 0;

  // Creates the object if needed. Inserting a key that exists changes nothing.
  virtual Result<void> insert(std::string_view oid, std::span<const std::string> keys) = 0;
  virtual Result<void> remove_key(std::string_view oid, std::string_view key) = 0;
  virtual Result<void> remove_object(std::string_view oid) = 0;
  // Gives kConflict if the object changed since `version` was read. This is what keeps an entry
  // that ingress adds while the scheduler finishes the object. Version 0 means missing and
  // gives kInvalid before any operation.
  virtual Result<void> remove_object_if_version(std::string_view oid, std::uint64_t version) = 0;
};

class CounterStore : public ObjectLister {
 public:
  using ReadResult = Result<std::optional<std::string>>;
  // One independent read per object, returned in input order. Missing objects and keys
  // both give nullopt. All operations complete before return, even on partial failure.
  virtual std::vector<ReadResult> read_each(std::span<const std::string> oids,
                                            std::string_view key) = 0;

  struct Deletion {
    std::string oid;
    std::string expected;
  };

  // Independent compare_and_delete operations for a single key. Like read_each,
  // finish all operations and report each result in input order.
  virtual std::vector<Result<void>> compare_and_delete_each(std::span<const Deletion> items,
                                                            std::string_view key) = 0;

  // Returns only the keys that exist. Values are unparsed, so that a caller can compare against
  // exactly the bytes it saw, even if they are not a valid counter.
  virtual Result<std::map<std::string, std::string>> read(std::string_view oid,
                                                          std::span<const std::string> keys) = 0;
  virtual Result<Page<KeyValue>> read_page(std::string_view oid, std::string_view start_after,
                                           std::size_t max) = 0;

  struct Update {
    std::string key;
    std::string expected;
    std::int64_t total = 0;
  };

  // Creates the object if needed. Applies all updates, or none with kConflict.
  virtual Result<void> compare_and_swap(std::string_view oid, std::span<const Update> updates) = 0;
  // `expected` must not be empty. A different or absent key gives kConflict, a missing object
  // kNotFound.
  virtual Result<void> compare_and_delete(std::string_view oid, std::string_view key,
                                          std::string_view expected) = 0;
  virtual Result<void> remove_object(std::string_view oid) = 0;
};

class ControlStore : public ObjectLister {
 public:
  // A missing record gives kNotFound, a malformed one kInvalid.
  virtual Result<BucketControl> read(const BucketId& bucket) = 0;
  // Gives kConflict if the record exists; it is never overwritten.
  virtual Result<void> create(const BucketId& bucket, const BucketControl& control) = 0;
  // Changes only the name. A missing record gives kNotFound.
  virtual Result<void> rename(const BucketId& bucket, std::string_view bucket_name) = 0;
  // ACTIVE to DELETED, and DELETED to PURGED. Any other current status gives kConflict.
  virtual Result<void> mark_deleted(const BucketId& bucket, std::int64_t day) = 0;
  virtual Result<void> mark_purged(const BucketId& bucket) = 0;
};

// The length of a "day" is one cluster-wide setting, because day numbers are part of object names.
class ModeStore {
 public:
  virtual ~ModeStore() = default;

  // 86400 when never set; kInvalid when the record is malformed.
  virtual Result<std::int64_t> read_day_seconds() = 0;
  virtual Result<void> write_day_seconds(std::int64_t day_seconds) = 0;
};

}  // namespace tiering
