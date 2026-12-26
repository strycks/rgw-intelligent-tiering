// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include "tiering/bucket_control.h"
#include "tiering/error.h"
#include "tiering/store.h"

namespace tiering {

enum class FakePool { State, Schedule, Counter, Control, Mode };
enum class FakeOp {
  Read,
  Page,
  Swap,
  Delete,
  Remove,
  List,
  HasKey,
  Insert,
  RemoveKey,
  RemoveIfVersion,
  Create,
  Rename,
  MarkDeleted,
  MarkPurged,
  WriteDaySeconds
};

// Views refer to the caller's arguments and are valid for the duration of the hook.
struct FakeCall {
  FakeOp op;
  std::string_view oid{};
  std::string_view key{};
  std::string_view expected{};
  std::string_view desired{};
  std::span<const std::string> keys{};
  std::span<const CounterStore::Update> updates{};
  std::size_t max = 0;
  std::uint64_t version = 0;
  std::int64_t day = 0;
  const BucketControl* control = nullptr;
  std::stop_token stop{};
};

enum class FakeAction { Proceed, LoseReply };

class FakeFaults {
 public:
  using Hook = std::function<Result<FakeAction>(std::size_t, const FakeCall&)>;
  void set_hook(FakeOp op, Hook hook);
  std::size_t calls(FakeOp op) const;
  Result<FakeAction> before(const FakeCall& call);

 private:
  mutable std::mutex mutex_;
  std::map<FakeOp, Hook> hooks_;
  std::map<FakeOp, std::size_t> counts_;
};

template <class Interface>
struct FakeStore : Interface {
  FakeFaults faults;
};

struct FakeData;

class FakePools {
 public:
  FakePools();
  std::unique_ptr<FakeStore<StateStore>> state();
  std::unique_ptr<FakeStore<ScheduleStore>> schedule();
  std::unique_ptr<FakeStore<CounterStore>> counter();
  std::unique_ptr<FakeStore<ControlStore>> control();
  std::unique_ptr<FakeStore<ModeStore>> mode();

  void set(FakePool pool, std::string oid, std::string key, std::string value);
  std::optional<std::string> get(FakePool pool, std::string_view oid, std::string_view key) const;
  std::vector<std::string> names(FakePool pool) const;

 private:
  std::shared_ptr<FakeData> data_;
};

}  // namespace tiering
