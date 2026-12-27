// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/store.h"

#include <gtest/gtest.h>

#ifdef TIERING_HAVE_RADOS
#include <cstdlib>
#include <rados/librados.hpp>
#include <random>
#include <utility>

#include "tiering/rados_cluster.h"
#endif

#include <array>
#include <cstddef>
#include <map>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "tiering/bucket_control.h"
#include "tiering/error.h"
#include "tiering/fake_pools.h"
#include "tiering/identity.h"
#include "tiering/rados_names.h"

namespace tiering {
namespace {

template <class T>
void expect_error(const Result<T>& result, ErrorKind kind) {
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().kind, kind);
}

void expect_value(const Result<std::optional<std::string>>& result,
                  const std::optional<std::string>& expected) {
  ASSERT_TRUE(result);
  EXPECT_EQ(*result, expected);
}

enum class Backend { Fake, Rados };

class Stores : public testing::TestWithParam<Backend> {
 protected:
  void SetUp() override {
    if (GetParam() == Backend::Fake) {
      return;
    }
#ifdef TIERING_HAVE_RADOS
    const char* conf = std::getenv("TIERING_TEST_CONF");
    if (!conf) {
      GTEST_SKIP() << "Set TIERING_TEST_CONF to a disposable cluster configuration";
    }
    admin.emplace();
    ASSERT_EQ(admin->init(nullptr), 0);
    ASSERT_EQ(admin->conf_read_file(conf), 0);
    ASSERT_EQ(admin->connect(), 0);
    const auto name = "tiering-test-" + std::to_string(std::random_device{}());
    ASSERT_EQ(admin->pool_create(name.c_str()), 0);
    pool = name;
    RadosOptions options;
    options.conf = conf;
    options.state_pool = options.counter_pool = options.schedule_pool = options.control_pool = pool;
    options.base_namespace = "contract";
    options.osd_timeout_seconds = 30;
    options.mon_timeout_seconds = 30;
    auto cluster = RadosCluster::connect(options);
    ASSERT_TRUE(cluster) << cluster.error().code;
    auto s = cluster->state(60);
    auto c = cluster->counter(60);
    auto ctl = cluster->control(60);
    auto jobs = cluster->schedule(60);
    auto m = cluster->mode();
    ASSERT_TRUE(s && c && ctl && jobs && m);
    state = std::move(*s);
    counter = std::move(*c);
    control = std::move(*ctl);
    schedule = std::move(*jobs);
    mode = std::move(*m);
#else
    GTEST_SKIP() << "No librados C++ headers";
#endif
  }

#ifdef TIERING_HAVE_RADOS
  std::optional<librados::Rados> admin;
  std::string pool;

  void TearDown() override {
    if (admin && !pool.empty()) {
      EXPECT_EQ(admin->pool_delete(pool.c_str()), 0);
    }
  }
#endif

  void seed(FakePool target, const std::string& oid, const std::string& key,
            const std::string& value) {
    if (GetParam() == Backend::Fake) {
      pools.set(target, oid, key, value);
      return;
    }
#ifdef TIERING_HAVE_RADOS
    ASSERT_TRUE(admin.has_value());
    librados::IoCtx io;
    ASSERT_EQ(admin->ioctx_create(pool.c_str(), io), 0);
    if (target != FakePool::Mode) {
      io.set_namespace("contract-d60");
    }
    librados::bufferlist data;
    data.append(value);
    std::map<std::string, librados::bufferlist> fields{{ key, data }};
    ASSERT_EQ(io.omap_set(oid, fields), 0);
#endif
  }

  FakePools pools;
  std::unique_ptr<StateStore> state = pools.state();
  std::unique_ptr<CounterStore> counter = pools.counter();
  std::unique_ptr<ControlStore> control = pools.control();
  std::unique_ptr<ScheduleStore> schedule = pools.schedule();
  std::unique_ptr<ModeStore> mode = pools.mode();
};

TEST_P(Stores, ListingSeesEveryObjectAndAllowsReentrantReads) {
  std::map<std::string, int> seen;
  // Cross a full 256-object cursor page. Each seed uses a separate I/O context.
  std::map<std::string, int> expected;
  for (int i = 0; i < 264; ++i) {
    expected.emplace(std::to_string(i), 1);
  }
  {
    std::vector<std::jthread> writers;
    writers.reserve(8);
    for (int lane = 0; lane < 8; ++lane) {
      writers.emplace_back([&, lane] {
        for (int i = lane; i < 264; i += 8) {
          seed(FakePool::State, std::to_string(i), "key", "value");
        }
      });
    }
  }
  ASSERT_TRUE(state->list_objects(
      [&](std::string_view name) -> Result<void> {
        ++seen[std::string(name)];
        if (seen.size() == 1) {
          expect_value(state->read(name, "key"), "value");
        }
        return {};
      },
      {}));
  EXPECT_EQ(seen, expected);
}

TEST_P(Stores, RejectsEmbeddedNulInObjectNames) {
  const std::string oid("o\0x", 3);
  expect_error(state->compare_and_swap(oid, "k", "", "value"), ErrorKind::kPermanent);
  expect_error(schedule->insert(oid, {}), ErrorKind::kPermanent);
  expect_error(counter->read(oid, {}), ErrorKind::kPermanent);
  expect_error(counter->remove_object(oid), ErrorKind::kPermanent);
  expect_error(schedule->remove_object_if_version(oid, 1), ErrorKind::kPermanent);
  expect_error(control->read({"", oid}), ErrorKind::kPermanent);
}

TEST_P(Stores, EmptyComparisonMatchesAbsentOrEmptyState) {
  expect_value(state->read("s", "a"), std::optional<std::string>{});
  expect_error(state->compare_and_swap("s", "a", "old", "v"), ErrorKind::kNotFound);
  expect_error(state->compare_and_delete("s", "a", "old"), ErrorKind::kNotFound);
  ASSERT_TRUE(state->compare_and_swap("s", "a", "", "v"));
  expect_error(state->compare_and_swap("s", "a", "", "new"), ErrorKind::kConflict);
  expect_error(state->compare_and_delete("s", "b", "v"), ErrorKind::kConflict);
  ASSERT_TRUE(state->compare_and_swap("s", "b", "", "created"));
  seed(FakePool::State, "s", "b", "");
  expect_value(state->read("s", "b"), "");
  ASSERT_TRUE(state->compare_and_swap("s", "b", "", "new"));
  expect_value(state->read("s", "b"), "new");
  ASSERT_TRUE(state->compare_and_swap("s", "a", "v", "next"));
  expect_error(state->compare_and_delete("s", "a", "v"), ErrorKind::kConflict);
  expect_error(state->compare_and_delete("s", "a", ""), ErrorKind::kInvalid);
  ASSERT_TRUE(state->compare_and_delete("s", "a", "next"));
  expect_value(state->read("s", "b"), "new");
  expect_value(state->read("s", "a"), std::optional<std::string>{});
  EXPECT_TRUE(state->remove_object("s"));
  EXPECT_TRUE(state->remove_object("s"));
}

TEST_P(Stores, RejectsEmptyDesiredStateBeforeWriting) {
  expect_error(state->compare_and_swap("s", "k", "", ""), ErrorKind::kInvalid);
  expect_value(state->read("s", "k"), std::nullopt);
  ASSERT_TRUE(state->compare_and_swap("s", "k", "", "old"));
  expect_error(state->compare_and_swap("s", "k", "old", ""), ErrorKind::kInvalid);
  expect_value(state->read("s", "k"), "old");
}

TEST_P(Stores, CounterBatchComparesRawValuesBeforeAnyWrite) {
  using Update = CounterStore::Update;
  const std::array<std::string, 3> keys{"a", "b", "missing"};
  expect_error(counter->compare_and_delete("c", "a", "1"), ErrorKind::kNotFound);
  expect_error(counter->compare_and_swap("c", {}), ErrorKind::kInvalid);
  expect_error(counter->compare_and_delete("c", "a", ""), ErrorKind::kInvalid);
  expect_error(counter->compare_and_swap("c", std::array{Update{"a", "1", 2}}),
               ErrorKind::kConflict);
  expect_error(counter->compare_and_delete("c", "a", "1"), ErrorKind::kNotFound);
  auto empty = counter->read("c", keys);
  ASSERT_TRUE(empty);
  EXPECT_TRUE(empty->empty());
  ASSERT_TRUE(counter->compare_and_swap("c", std::array{Update{"a", "", 1}, Update{"b", "", 2}}));
  expect_error(counter->compare_and_swap("c", std::array{Update{"a", "1", 3}, Update{"b", "0", 4}}),
               ErrorKind::kConflict);
  auto no_keys = counter->read("c", {});
  ASSERT_TRUE(no_keys);
  EXPECT_TRUE(no_keys->empty());
  auto values = counter->read("c", keys);
  ASSERT_TRUE(values);
  EXPECT_EQ(values->size(), 2U);
  EXPECT_EQ(values->at("a"), "1");
  EXPECT_EQ(values->at("b"), "2");
  ASSERT_TRUE(counter->compare_and_swap("c", std::array{Update{"a", "1", 3}, Update{"b", "2", 4}}));
  expect_error(counter->compare_and_delete("c", "a", "1"), ErrorKind::kConflict);
  EXPECT_TRUE(counter->compare_and_delete("c", "a", "3"));
  expect_error(counter->compare_and_delete("c", "a", "3"), ErrorKind::kConflict);
  auto page = counter->read_page("c", "", 1);
  ASSERT_TRUE(page);
  EXPECT_EQ(page->entries, (std::vector<KeyValue>{{"b", "4"}}));
  EXPECT_FALSE(page->more);
  EXPECT_TRUE(counter->remove_object("c"));
  EXPECT_TRUE(counter->remove_object("c"));
}

TEST_P(Stores, StaleCounterWriteCannotRollBackTotal) {
  using Update = CounterStore::Update;
  ASSERT_TRUE(counter->compare_and_swap("c", std::array{Update{"k", "", 112}}));
  expect_error(counter->compare_and_swap("c", std::array{Update{"k", "100", 107}}),
               ErrorKind::kConflict);
  auto values = counter->read("c", std::array<std::string, 1>{"k"});
  ASSERT_TRUE(values);
  EXPECT_EQ(values->at("k"), "112");
}

TEST_P(Stores, BinaryKeyCasLeavesLongerSiblingUntouched) {
  const std::string key = "a\xff" + std::string("b");
  const std::string sibling = key + "x";
  ASSERT_TRUE(state->compare_and_swap("s", sibling, "", "other"));
  ASSERT_TRUE(state->compare_and_swap("s", key, "", "first"));
  ASSERT_TRUE(state->compare_and_swap("s", key, "first", "second"));
  expect_error(state->compare_and_swap("s", key, "first", "stale"), ErrorKind::kConflict);
  expect_value(state->read("s", key), "second");
  expect_value(state->read("s", sibling), "other");
}

TEST_P(Stores, BinaryPagesResumeAfterTheWholeKey) {
  const std::array<std::string, 3> keys{"a", std::string("a\0b", 3), "a\xff"};
  auto empty = state->read_page("s", "", 2);
  ASSERT_TRUE(empty);
  EXPECT_TRUE(empty->entries.empty());
  EXPECT_FALSE(empty->more);
  for (const auto& key : keys) {
    ASSERT_TRUE(state->compare_and_swap("s", key, "", key));
  }
  auto zero = state->read_page("s", "", 0);
  ASSERT_TRUE(zero);
  EXPECT_TRUE(zero->entries.empty());
  EXPECT_TRUE(zero->more);
  auto all = state->read_page("s", "", 4);
  ASSERT_TRUE(all);
  EXPECT_FALSE(all->more);
  EXPECT_EQ(all->entries.size(), 3U);
  auto first = state->read_page("s", "", 2);
  ASSERT_TRUE(first);
  EXPECT_TRUE(first->more);
  EXPECT_EQ(first->entries, (std::vector<KeyValue>{{keys[0], keys[0]}, {keys[1], keys[1]}}));
  auto last = state->read_page("s", keys[1], 1);
  ASSERT_TRUE(last);
  EXPECT_FALSE(last->more);
  EXPECT_EQ(last->entries, (std::vector<KeyValue>{{keys[2], keys[2]}}));
  for (const auto& key : keys) {
    EXPECT_TRUE(state->compare_and_delete("s", key, key));
  }
  expect_error(state->read(std::string("o\0x", 3), "k"), ErrorKind::kPermanent);
}

TEST_P(Stores, BinaryCounterAndSchedulePagesRespectLimits) {
  const std::array<std::string, 3> keys{"a", std::string("a\0b", 3), "a\xff"};
  using Update = CounterStore::Update;
  ASSERT_TRUE(counter->compare_and_swap(
      "c", std::array{Update{keys[0], "", 1}, Update{keys[1], "", 2}, Update{keys[2], "", 3}}));
  ASSERT_TRUE(schedule->insert("o", keys));
  for (unsigned limit : {0U, 2U, 3U, 4U}) {
    auto counts = counter->read_page("c", "", limit);
    auto jobs = schedule->read_page("o", "", limit);
    ASSERT_TRUE(counts);
    ASSERT_TRUE(jobs);
    EXPECT_EQ(counts->more, limit < 3);
    EXPECT_EQ(jobs->more, limit < 3);
    EXPECT_GT(jobs->version, 0U);
    const auto size = limit < 3 ? limit : 3U;
    ASSERT_EQ(counts->entries.size(), size);
    ASSERT_EQ(jobs->keys.size(), size);
    for (unsigned i = 0; i < size; ++i) {
      EXPECT_EQ(counts->entries[i], (KeyValue{keys[i], std::to_string(i + 1)}));
      EXPECT_EQ(jobs->keys[i], keys[i]);
    }
  }
  auto counts = counter->read_page("c", keys[1], 1);
  auto jobs = schedule->read_page("o", keys[1], 1);
  ASSERT_TRUE(counts);
  ASSERT_TRUE(jobs);
  EXPECT_EQ(counts->entries, (std::vector<KeyValue>{{keys[2], "3"}}));
  EXPECT_EQ(jobs->keys, std::vector<std::string>{keys[2]});
  EXPECT_FALSE(counts->more);
  EXPECT_FALSE(jobs->more);
}

TEST_P(Stores, VersionProtectsConcurrentInsertAndRecreation) {
  const std::array<std::string, 2> keys{"a", "b"};
  expect_error(schedule->remove_object_if_version("o", 0), ErrorKind::kInvalid);
  ASSERT_TRUE(schedule->remove_key("o", "absent"));
  ASSERT_TRUE(schedule->insert("o", {}));
  auto missing = schedule->read_page("o", "", 2);
  ASSERT_TRUE(missing);
  EXPECT_EQ(missing->version, 0U);
  EXPECT_TRUE(missing->keys.empty());
  EXPECT_FALSE(missing->more);
  ASSERT_TRUE(schedule->remove_object_if_version("o", 1));
  ASSERT_TRUE(schedule->insert("o", keys));
  ASSERT_TRUE(schedule->insert("o", keys));
  auto first = schedule->read_page("o", "", 2);
  ASSERT_TRUE(first);
  EXPECT_EQ(first->keys, (std::vector<std::string>{"a", "b"}));
  EXPECT_FALSE(first->more);
  EXPECT_GT(first->version, 0U);
  expect_error(schedule->remove_object_if_version("o", 0), ErrorKind::kInvalid);
  ASSERT_TRUE(schedule->insert("o", {}));
  auto unchanged = schedule->read_page("o", "", 2);
  ASSERT_TRUE(unchanged);
  EXPECT_EQ(unchanged->version, first->version);
  EXPECT_EQ(unchanged->keys, first->keys);
  ASSERT_TRUE(schedule->insert("o", std::array<std::string, 1>{"c"}));
  expect_error(schedule->remove_object_if_version("o", first->version), ErrorKind::kConflict);
  auto next = schedule->read_page("o", "", 2);
  ASSERT_TRUE(next);
  EXPECT_TRUE(next->more);
  EXPECT_GT(next->version, first->version);
  EXPECT_EQ(schedule->has_key("o", "c"), true);
  ASSERT_TRUE(schedule->remove_key("o", "c"));
  EXPECT_EQ(schedule->has_key("o", "c"), false);
  auto removed = schedule->read_page("o", "", 2);
  ASSERT_TRUE(removed);
  EXPECT_GT(removed->version, next->version);
  ASSERT_TRUE(schedule->remove_object("o"));
  ASSERT_TRUE(schedule->insert("o", keys));
  expect_error(schedule->remove_object_if_version("o", removed->version), ErrorKind::kConflict);
  auto fresh = schedule->read_page("o", "a", 2);
  ASSERT_TRUE(fresh);
  EXPECT_EQ(fresh->keys, std::vector<std::string>{"b"});
  EXPECT_GT(fresh->version, removed->version);
  EXPECT_TRUE(schedule->remove_object_if_version("o", fresh->version));
  EXPECT_TRUE(schedule->remove_object_if_version("o", fresh->version));
  EXPECT_EQ(schedule->has_key("o", "b"), false);
}

TEST_P(Stores, EmptyObjectVersionGuardsConcurrentInsertAndRemoval) {
  const std::string oid = "empty-guard";
  const std::array<std::string, 1> first_key{"k1"};
  const std::array<std::string, 1> racing_key{"k2"};

  ASSERT_TRUE(schedule->insert(oid, first_key));
  auto populated = schedule->read_page(oid, "", 10);
  ASSERT_TRUE(populated);
  EXPECT_GT(populated->version, 0U);
  EXPECT_EQ(populated->keys, (std::vector<std::string>{"k1"}));

  ASSERT_TRUE(schedule->remove_key(oid, "k1"));
  auto emptied = schedule->read_page(oid, "", 10);
  ASSERT_TRUE(emptied);
  EXPECT_TRUE(emptied->keys.empty());
  EXPECT_FALSE(emptied->more);
  EXPECT_GT(emptied->version, populated->version);

  // An insert between reading the empty version and conditional removal must survive.
  ASSERT_TRUE(schedule->insert(oid, racing_key));
  expect_error(schedule->remove_object_if_version(oid, emptied->version), ErrorKind::kConflict);
  auto after_race = schedule->read_page(oid, "", 10);
  ASSERT_TRUE(after_race);
  EXPECT_EQ(after_race->keys, (std::vector<std::string>{"k2"}));
  EXPECT_GT(after_race->version, emptied->version);

  // Removing the last key again advances the empty version; unchanged removal leaves version 0.
  ASSERT_TRUE(schedule->remove_key(oid, "k2"));
  auto emptied_again = schedule->read_page(oid, "", 10);
  ASSERT_TRUE(emptied_again);
  EXPECT_TRUE(emptied_again->keys.empty());
  EXPECT_GT(emptied_again->version, after_race->version);
  ASSERT_TRUE(schedule->remove_object_if_version(oid, emptied_again->version));

  auto gone = schedule->read_page(oid, "", 10);
  ASSERT_TRUE(gone);
  EXPECT_TRUE(gone->keys.empty());
  EXPECT_EQ(gone->version, 0U);
  EXPECT_FALSE(gone->more);

  // Removing an already-absent object stays a no-op.
  EXPECT_TRUE(schedule->remove_object_if_version(oid, emptied_again->version));
}

TEST_P(Stores, ControlChangesOnlyAllowedFieldsAndStatuses) {
  expect_error(control->rename({"", "missing"}, "name"), ErrorKind::kNotFound);
  expect_error(control->read({"", "missing"}), ErrorKind::kNotFound);
  expect_error(control->mark_deleted({"", "missing"}, 1), ErrorKind::kNotFound);
  expect_error(control->mark_purged({"", "missing"}), ErrorKind::kNotFound);
  for (auto status : {kControlStatusActive, kControlStatusResharding, kControlStatusDeleted,
                      kControlStatusPurged}) {
    const BucketId bucket{"tenant", std::string(status)};
    BucketControl record{"name", 1, 64, std::string(status), 128, std::nullopt};
    if (status == kControlStatusDeleted || status == kControlStatusPurged) {
      record.deleted_day = 7;
    }
    ASSERT_TRUE(control->create(bucket, record)) << status;
    ASSERT_TRUE(control->rename(bucket, "new"));
    expect_error(control->create(bucket, record), ErrorKind::kConflict);
    record.bucket_name = "new";
    EXPECT_EQ(control->read(bucket), record);
    if (status == kControlStatusActive) {
      expect_error(control->mark_purged(bucket), ErrorKind::kConflict);
      expect_error(control->mark_deleted(bucket, -1), ErrorKind::kInvalid);
      EXPECT_EQ(control->read(bucket), record);
      ASSERT_TRUE(control->mark_deleted(bucket, 8));
      record.reshard_status = kControlStatusDeleted;
      record.deleted_day = 8;
    } else {
      expect_error(control->mark_deleted(bucket, 8), ErrorKind::kConflict);
      if (status == kControlStatusDeleted) {
        ASSERT_TRUE(control->mark_purged(bucket));
        record.reshard_status = kControlStatusPurged;
      } else {
        expect_error(control->mark_purged(bucket), ErrorKind::kConflict);
      }
    }
    EXPECT_EQ(control->read(bucket), record);
  }
}

TEST_P(Stores, ModeDefaultsAndPersists) {
  EXPECT_EQ(mode->read_day_seconds(), 86400);
  expect_error(mode->write_day_seconds(0), ErrorKind::kInvalid);
  expect_error(mode->write_day_seconds(86401), ErrorKind::kInvalid);
  EXPECT_EQ(mode->read_day_seconds(), 86400);
  seed(FakePool::Mode, std::string(kModeOid), "unrelated", "value");
  expect_error(mode->read_day_seconds(), ErrorKind::kInvalid);
  ASSERT_TRUE(mode->write_day_seconds(60));
  expect_value(state->read(kModeOid, kModeKeyDaySeconds), std::nullopt);
  seed(FakePool::State, std::string(kModeOid), std::string(kModeKeyDaySeconds), "120");
  EXPECT_EQ(mode->read_day_seconds(), 60);
}

TEST_P(Stores, ListingStopsOnVisitorFailureOrCancellation) {
  ASSERT_TRUE(state->compare_and_swap("a", "key", "", "v"));
  ASSERT_TRUE(state->compare_and_swap("b", "key", "", "v"));
  int calls = 0;
  expect_error(state->list_objects(
                   [&](std::string_view) -> Result<void> {
                     ++calls;
                     return fail(ErrorKind::kInvalid, "visitor failed");
                   },
                   {}),
               ErrorKind::kInvalid);
  EXPECT_EQ(calls, 1);
  std::stop_source source;
  expect_error(state->list_objects(
                   [&](std::string_view) -> Result<void> {
                     ++calls;
                     source.request_stop();
                     return {};
                   },
                   source.get_token()),
               ErrorKind::kCancelled);
  EXPECT_EQ(calls, 2);
  expect_error(state->list_objects(
                   [&](std::string_view) -> Result<void> {
                     ++calls;
                     return {};
                   },
                   source.get_token()),
               ErrorKind::kCancelled);
  EXPECT_EQ(calls, 2);
}

TEST_P(Stores, PreservesMalformedCounterBytesAndRejectsMalformedRecords) {
  seed(FakePool::Counter, "c", "raw", "007");
  seed(FakePool::Counter, "c", "valid", "10");
  const std::array<std::string, 3> keys{"new", "valid", "raw"};
  using Update = CounterStore::Update;
  ASSERT_TRUE(counter->compare_and_swap(
      "c", std::array{Update{"new", "", 1}, Update{"valid", "10", 11}, Update{"raw", "007", 8}}));
  expect_error(
      counter->compare_and_swap("c", std::array{Update{"new", "99", 2}, Update{"valid", "11", 12},
                                                Update{"raw", "8", 9}}),
      ErrorKind::kConflict);
  auto values = counter->read("c", keys);
  ASSERT_TRUE(values);
  EXPECT_EQ(*values,
            (std::map<std::string, std::string>{{"new", "1"}, {"valid", "11"}, {"raw", "8"}}));
  seed(FakePool::Control, ".b", "bucket_name", "bad");
  expect_error(control->read({"", "b"}), ErrorKind::kInvalid);
  seed(FakePool::Mode, std::string(kModeOid), std::string(kModeKeyDaySeconds), "00");
  expect_error(mode->read_day_seconds(), ErrorKind::kInvalid);
}

TEST_P(Stores, DeletesEachCounterIndependentlyInInputOrder) {
  EXPECT_TRUE(counter->compare_and_delete_each({}, "key").empty());
  const std::string binary("a\0b", 3);
  seed(FakePool::Counter, "first", "key", binary);
  seed(FakePool::Counter, "changed", "key", "01");
  seed(FakePool::Counter, "other", "other", "1");
  seed(FakePool::Counter, "last", "key", "4");
  const std::vector<CounterStore::Deletion> items{
      {"first", binary},           {"changed", "1"}, {"missing", "1"}, {"other", "1"}, {"last", ""},
      {std::string(1, '\0'), "4"}, {"last", "4"}};
  auto results = counter->compare_and_delete_each(items, "key");
  ASSERT_EQ(results.size(), items.size());
  EXPECT_TRUE(results[0]);
  expect_error(results[1], ErrorKind::kConflict);
  expect_error(results[2], ErrorKind::kNotFound);
  expect_error(results[3], ErrorKind::kConflict);
  expect_error(results[4], ErrorKind::kInvalid);
  expect_error(results[5], ErrorKind::kPermanent);
  EXPECT_TRUE(results[6]);
  auto reads = counter->read_each(std::array<std::string, 3>{"first", "changed", "last"}, "key");
  expect_value(reads[0], std::nullopt);
  expect_value(reads[1], "01");
  expect_value(reads[2], std::nullopt);
}

TEST_P(Stores, ReadsEachCounterInInputOrder) {
  EXPECT_TRUE(counter->read_each({}, "key").empty());
  std::vector<std::string> names;
  for (int i = 0; i < 80; ++i) {
    auto& oid = names.emplace_back("counter" + std::to_string(i));
    if (i % 4 != 0) {
      seed(FakePool::Counter, oid, i % 4 == 1 ? "other" : "key", i % 4 == 2 ? "" : oid);
    }
  }
  names[4] = std::string(1, '\0');
  auto results = counter->read_each(names, "key");
  ASSERT_EQ(results.size(), names.size());
  for (std::size_t i = 0; i < names.size(); ++i) {
    if (i == 4) {
      expect_error(results[i], ErrorKind::kPermanent);
    } else if (i % 4 < 2) {
      expect_value(results[i], std::nullopt);
    } else {
      expect_value(results[i], i % 4 == 2 ? "" : names[i]);
    }
  }
}

#ifndef TIERING_RADOS_TEST
TEST(FakeCounters, ContinuesAfterFailedRead) {
  FakePools pools;
  auto store = pools.counter();
  store->faults.set_hook(FakeOp::Read, [](std::size_t, const FakeCall& call) -> Result<FakeAction> {
    if (call.oid == "bad") {
      return fail(ErrorKind::kTransient, "unavailable");
    }
    return FakeAction::Proceed;
  });
  pools.set(FakePool::Counter, "last", "key", "9");
  auto results = store->read_each(std::array<std::string, 3>{"missing", "bad", "last"}, "key");
  ASSERT_EQ(results.size(), 3U);
  expect_value(results[0], std::nullopt);
  expect_error(results[1], ErrorKind::kTransient);
  expect_value(results[2], "9");
  EXPECT_EQ(store->faults.calls(FakeOp::Read), 3U);
}
#endif

TEST_P(Stores, EmptyCounterIsPresentAndCanBeReset) {
  using Update = CounterStore::Update;
  const std::array<std::string, 2> keys{"absent", "empty"};
  seed(FakePool::Counter, "c", "empty", "");
  auto values = counter->read("c", keys);
  ASSERT_TRUE(values);
  EXPECT_FALSE(values->contains("absent"));
  EXPECT_EQ(values->at("empty"), "");
  ASSERT_TRUE(
      counter->compare_and_swap("c", std::array{Update{"absent", "", 1}, Update{"empty", "", 2}}));
  expect_error(counter->compare_and_swap("c", std::array{Update{"empty", "", 3}}),
               ErrorKind::kConflict);
  values = counter->read("c", keys);
  ASSERT_TRUE(values);
  EXPECT_EQ(values->at("absent"), "1");
  EXPECT_EQ(values->at("empty"), "2");
}

#ifdef TIERING_RADOS_TEST
constexpr Backend kBackend = Backend::Rados;
#else
constexpr Backend kBackend = Backend::Fake;
#endif

INSTANTIATE_TEST_SUITE_P(Contract, Stores, testing::Values(kBackend),
                         [](const testing::TestParamInfo<Backend>& parameter) {
                           return parameter.param == Backend::Fake ? "Fake" : "Rados";
                         });

}  // namespace
}  // namespace tiering
