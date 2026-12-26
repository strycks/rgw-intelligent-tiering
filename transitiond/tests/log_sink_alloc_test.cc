// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>
#include <sys/types.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <new>
#include <string>
#include <thread>

#include "daemon/log_sink.h"

static thread_local int tl_alloc_count = 0;
static thread_local int tl_fail_next_n = 0;
static std::atomic<bool> g_fail_non_main_threads{false};
static const auto g_main_thread_id = std::this_thread::get_id();

// GNU ld redirects scalar and array allocations in this binary. Delegating to
// the real operators preserves the allocator's matching deallocation routines.
extern "C" void* real_scalar(std::size_t) asm("__real__Znwm");
extern "C" void* real_array(std::size_t) asm("__real__Znam");
extern "C" void* wrap_scalar(std::size_t) asm("__wrap__Znwm");
extern "C" void* wrap_array(std::size_t) asm("__wrap__Znam");

static void before_allocation() {
  if (g_fail_non_main_threads.load(std::memory_order_acquire) &&
      std::this_thread::get_id() != g_main_thread_id) {
    throw std::bad_alloc();
  }
  ++tl_alloc_count;
  if (tl_fail_next_n > 0) {
    --tl_fail_next_n;
    throw std::bad_alloc();
  }
}

void* wrap_scalar(std::size_t size) {
  before_allocation();
  return real_scalar(size);
}

void* wrap_array(std::size_t size) {
  before_allocation();
  return real_array(size);
}

namespace rgw::tier::transition {

TEST(LogSinkAlloc, CopyRecordFailure) {
  int p[2];
  ASSERT_EQ(pipe(p), 0);
  LogSink sink(p[1], 16);

  std::string long_record(100, 'x');  // Exceeds SSO (15 bytes in libstdc++)

  // Inject failure for the next allocation
  tl_fail_next_n = 1;
  bool ok = sink.try_emit(long_record);
  ASSERT_FALSE(ok);
  ASSERT_EQ(sink.dropped(), 1);

  close(p[0]);
  close(p[1]);
}

TEST(LogSinkAlloc, NewlineNoExtraAllocation) {
  int p[2];
  ASSERT_EQ(pipe(p), 0);
  LogSink sink(p[1], 16);

  std::string long_record(100, 'x');

  tl_alloc_count = 0;
  bool ok = sink.try_emit(long_record);
  ASSERT_TRUE(ok);
  // Exactly 1 allocation from reserve(line.size() + 1); appending '\n' must not reallocate
  ASSERT_EQ(tl_alloc_count, 1);
  ASSERT_EQ(sink.dropped(), 0);

  close(p[0]);
  close(p[1]);
}

TEST(LogSinkAlloc, EnqueueNoAllocation) {
  int p[2];
  ASSERT_EQ(pipe(p), 0);
  const size_t cap = 16;
  LogSink sink(p[1], cap);

  // 7 bytes fits into SSO with trailing '\n' (total 8 bytes)
  std::string short_record = "1234567";

  // Enqueue until ring is full (cap records)
  for (size_t i = 0; i < cap; ++i) {
    int count_before = tl_alloc_count;
    bool ok = sink.try_emit(short_record);
    ASSERT_TRUE(ok);
    ASSERT_EQ(tl_alloc_count, count_before);
  }

  // Ring is now full. One more call must be rejected with 0 allocations.
  int count_before_reject = tl_alloc_count;
  bool ok = sink.try_emit(short_record);
  ASSERT_FALSE(ok);
  ASSERT_EQ(tl_alloc_count, count_before_reject);
  ASSERT_EQ(sink.dropped(), 1);

  close(p[0]);
  close(p[1]);
}

TEST(LogSinkAlloc, WriterNoAllocation) {
  int p[2];
  ASSERT_EQ(pipe(p), 0);
  const size_t count = 100;
  LogSink sink(p[1], count);

  std::string record = "{\"event\":\"writer_no_alloc\"}";
  for (size_t i = 0; i < count; ++i) {
    ASSERT_TRUE(sink.try_emit(record));
  }

  // Enable allocation failures for all non-main threads (i.e. the writer thread)
  g_fail_non_main_threads.store(true, std::memory_order_release);
  sink.start();

  // Reader thread reads all records using stack buffer (no dynamic allocation)
  char all_bytes[65536];
  std::atomic<size_t> total_bytes{0};
  std::jthread reader([&]() {
    while (true) {
      size_t curr = total_bytes.load();
      if (curr >= sizeof(all_bytes)) {
        break;
      }
      ssize_t n = read(p[0], all_bytes + curr, sizeof(all_bytes) - curr);
      if (n <= 0) {
        break;
      }
      total_bytes.fetch_add(static_cast<size_t>(n));
      if (total_bytes.load() >= count * (record.size() + 1)) {
        break;
      }
    }
  });

  bool stopped = sink.stop(std::chrono::steady_clock::now() + std::chrono::seconds(5));
  ASSERT_TRUE(stopped);

  if (reader.joinable()) {
    reader.join();
  }

  g_fail_non_main_threads.store(false, std::memory_order_release);

  ASSERT_EQ(sink.written(), count);
  ASSERT_EQ(sink.write_errors(), 0);

  // Count newlines in output
  size_t lines = 0;
  for (size_t i = 0; i < total_bytes.load(); ++i) {
    if (all_bytes[i] == '\n') {
      ++lines;
    }
  }
  ASSERT_EQ(lines, count);

  close(p[0]);
  close(p[1]);
}

TEST(LogSinkAlloc, SinkReusableAfterFailures) {
  tl_fail_next_n = 0;
  g_fail_non_main_threads.store(false, std::memory_order_release);

  int p[2];
  ASSERT_EQ(pipe(p), 0);
  LogSink sink(p[1], 16);
  sink.start();

  for (int i = 0; i < 10; ++i) {
    ASSERT_TRUE(sink.try_emit("{\"event\":\"healthy\"}"));
  }

  bool stopped = sink.stop(std::chrono::steady_clock::now() + std::chrono::seconds(5));
  ASSERT_TRUE(stopped);

  char buf[4096];
  ssize_t n = read(p[0], buf, sizeof(buf));
  ASSERT_TRUE(n > 0);

  ASSERT_EQ(sink.written(), 10);
  ASSERT_EQ(sink.dropped(), 0);
  ASSERT_EQ(sink.write_errors(), 0);

  close(p[0]);
  close(p[1]);
}

}  // namespace rgw::tier::transition
