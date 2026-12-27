// SPDX-License-Identifier: LGPL-2.1-or-later
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

#include "tiering/agent/countersum.h"
#include "tiering/agent/job.h"
#include "tiering/agent/worker.h"
#include "tiering/bucket_control.h"
#include "tiering/error.h"
#include "tiering/store.h"

namespace tiering::agent {
Worker::ResultCode Worker::mark_deleted(Task& t) {
  t.log.path = "bucket_deleted";
  const auto& bucket = t.job().bucket;
  auto result = shared_.controls.mark_deleted(*stores_.control, bucket, t.log.today);
  if (result) {
    ++shared_.metrics.bucket_marked_deleted;
  } else {
    auto kind = result.error().kind;
    if (kind == ErrorKind::kNotFound) {
      return t.drop("control_missing");
    }
    if (kind != ErrorKind::kConflict && kind != ErrorKind::kUnknownOutcome) {
      return t.drop(reason("control_write", result.error()));
    }
    auto ctl = shared_.controls.get(*stores_.control, bucket);
    if (!ctl) {
      return t.drop(reason("control_error", ctl.error()));
    }
    // Either terminal status already satisfies the deletion goal.
    if (ctl->reshard_status != kControlStatusDeleted &&
        ctl->reshard_status != kControlStatusPurged) {
      return t.drop(kind == ErrorKind::kConflict ? "bucket_mark_conflict" : "bucket_mark_unknown");
    }
  }
  return schedule(t);
}

Worker::ResultCode Worker::tombstone(Task& t) {
  t.log.path = "tombstone";
  auto next = gc_day(t.log.today, t.job().inflight_key(), shared_.config.gc_after_days,
                     shared_.config.gc_spread_days);
  if (!next) {
    return t.drop("overflow");
  }
  // Keep the existing GC schedule when the counter total has not moved since the tombstone was
  // written, avoiding a pointless generation bump.
  if (t.state.deleted && t.state.last_cnt == t.total) {
    return gc_wait(t);
  }
  t.log.score_after = 0;
  return save(t, {t.state.generation + 1, 0, t.log.today, *next, t.total, true, std::nullopt});
}

Worker::ResultCode Worker::gc_wait(Task& t) {
  t.log.path = "gc_wait";
  // Insert the tombstone's GC day (which may already be due on manual eval) before schedule()
  // cleans up any closed entry.
  if (!insert(t, t.state.next_eval_day)) {
    return ResultCode::Dropped;
  }
  t.log.next_eval_day = t.state.next_eval_day;
  return schedule(t);
}

Worker::ResultCode Worker::collect(Task& t, const Snapshot& snap) {
  t.log.path = "gc";
  std::vector<CounterStore::Deletion> items;
  for (const auto& item : snap.items) {
    if (item.raw) {
      items.push_back({item.oid, *item.raw});
    }
  }

  const auto& key = t.job().key;
  auto results = stores_.counters->compare_and_delete_each(items, key);
  // Keep inspecting all results after the first failure so counters_deleted stays accurate for
  // deletions that did succeed.
  std::optional<ResultCode> first;
  for (std::size_t i = 0; i < items.size(); ++i) {
    if (results[i]) {
      ++t.log.counters_deleted;
      continue;
    }
    const auto& error = results[i].error();
    if (error.kind == ErrorKind::kNotFound) {
      continue;
    }
    bool unknown = error.kind == ErrorKind::kUnknownOutcome;
    if (!unknown && error.kind != ErrorKind::kConflict) {
      if (!first) {
        first = t.drop(reason("gc_counter_delete", error));
      }
      continue;
    }
    // Readback classifies current bytes, not write history: a deleted counter can be recreated at
    // the same count, and equal bytes after an unknown delete do not prove the delete failed.
    const auto& item = items[i];
    auto read = stores_.counters->read(item.oid, {&key, 1});
    if (!read) {
      if (!first) {
        first = t.drop(reason(unknown ? "gc_counter_unknown" : "gc_counter_delete", read.error()));
      }
    } else if (!read->contains(key)) {
      if (unknown) {
        ++t.log.counters_deleted;
      }
    } else if (!first) {
      first = unknown && read->at(key) == item.expected ? t.drop("gc_counter_unknown")
                                                        : ResultCode::Conflict;
    }
  }

  // Delete the state record only after every counter from the snapshot is gone; returning here
  // keeps both the tombstone and schedule entry so a later pass can finish GC.
  if (first) {
    if (*first == ResultCode::Conflict) {
      ++shared_.metrics.gc_counter_conflict;
    }
    return *first;
  }

  if (hooks_.after_counters) {
    hooks_.after_counters(key);
  }
  auto result = cas(t, nullptr);
  if (result == Cas::Conflict) {
    return conflict(t);
  }
  if (result == Cas::Dropped) {
    return ResultCode::Dropped;
  }

  t.invalidate = true;
  t.log.state_deleted = true;
  ++shared_.metrics.gc_state_deleted;
  shared_.metrics.gc_counter_deleted += static_cast<std::uint64_t>(t.log.counters_deleted);
  return schedule(t);
}
}  // namespace tiering::agent
