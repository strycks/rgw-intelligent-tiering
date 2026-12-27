// SPDX-License-Identifier: LGPL-2.1-or-later
#include "../tools/ramp.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <ios>
#include <istream>
#include <nlohmann/json.hpp>
#include <sstream>
#include <stop_token>
#include <string>
#include <vector>

#include "../tools/flags.h"
#include "tiering/clock.h"
#include "tiering/error.h"
#include "tiering/fake_clock.h"
#include "tiering/transition.h"

namespace tiering::tools {
namespace {
using namespace std::chrono_literals;
using Outcome = TransitionOutcome;
constexpr auto kLine = R"({"bucket":"b","bucket_id":"bi","object":"o","target":"COLD"})";

Result<Items> load(const std::string& text) {
  std::istringstream input(text);
  return load_items(input, 256);
}

TEST(RampInput, SkipsBlanksAndAcceptsExactLimit) {
  std::string line = kLine;
  line.resize(256, ' ');
  auto items = load("\n \t\n" + line + "\r\n" + kLine +
                    R"(
{"bucket":"b3","bucket_id":"bi3","object":"o3","version_id":"v3","target":"HOT"}
)");
  ASSERT_TRUE(items);
  ASSERT_EQ(items->size(), 3U);
  EXPECT_EQ(items->front().object.storage_key, "o");
  EXPECT_EQ(items->back().object.storage_key, "o3\xffv3");
  EXPECT_EQ(items->back().target_storage_class, "HOT");
  EXPECT_EQ(items->front().object.bucket.instance, "bi");
  EXPECT_EQ(items->front().target_storage_class, "COLD");
}

TEST(RampInput, ReportsOversizedRecordByLine) {
  std::string large(257, ' ');
  EXPECT_EQ(load(large).error().message, "line 1 exceeds 256 bytes");
  EXPECT_EQ(load(std::string(kLine) + "\n\n" + large).error().message, "line 3 exceeds 256 bytes");
}

TEST(RampInput, RejectsReadErrors) {
  struct BrokenStream : std::stringbuf {
    using std::stringbuf::stringbuf;

    int_type underflow() override { throw std::ios_base::failure("read failed"); }
  };

  BrokenStream buffer(std::string(kLine) + "\n" + kLine + "\n");
  std::istream input(&buffer);
  auto result = load_items(input);
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error().kind, ErrorKind::kTransient);
  EXPECT_EQ(result.error().message, "read input after line 2");
}

TEST(RampInput, RejectsInvalidRecordsAndEmptyInput) {
  EXPECT_TRUE(load(std::string(kLine) + "\n{").error().message.starts_with("line 2:"));
  EXPECT_TRUE(load(R"({"unknown":true})").error().message.contains("unknown field"));
  EXPECT_EQ(load(R"({"bucket":"b","bucket_id":"bi","object":"o"})").error().message,
            "line 1: target is required");
  EXPECT_TRUE(load(std::string(kLine) + kLine).error().message.contains("unexpected extra token"));
  for (auto text : {"", "\n\n"}) {
    EXPECT_EQ(load(text).error().message, "no items in input");
  }
}

TEST(RampInput, ValidatesConcurrencyAndDuration) {
  for (int n : {-1, 0, 4097}) {
    EXPECT_FALSE(validate_flags(n, 1s));
  }
  for (int n : {1, 2, 4096}) {
    EXPECT_TRUE(validate_flags(n, 100ms));
  }
  EXPECT_FALSE(validate_flags(2, 0s));
  EXPECT_FALSE(validate_flags(2, -1s));
  EXPECT_EQ(parse_duration("0"), 0ns);
  EXPECT_EQ(parse_duration("-0"), 0ns);
  EXPECT_EQ(parse_duration("+0"), 0ns);
  EXPECT_EQ(parse_duration("1h2m3.5s"), 1h + 2min + 3500ms);
  EXPECT_EQ(duration_text(1h + 2min + 3500ms), "1h2m3.5s");
  EXPECT_EQ(parse_duration("0.29s"), 290ms);
  EXPECT_EQ(parse_duration("0.57s"), 570ms);
  EXPECT_EQ(parse_duration("0.58s"), 580ms);
  EXPECT_EQ(parse_duration("0.00000003s"), 30ns);
  EXPECT_EQ(parse_duration("0.57m"), 34s + 200ms);
  EXPECT_EQ(parse_duration("0.29h"), 1044s);
  EXPECT_EQ(parse_duration("1.000000001s"), 1s + 1ns);
  EXPECT_EQ(parse_duration("0.000000000001h"), 3ns);
  EXPECT_EQ(parse_duration("0.00000000000028h"), 1ns);
  EXPECT_EQ(parse_duration("0.0000000000167m"), 1ns);
  EXPECT_EQ(parse_duration("0.999999999999999999s"), 1s);
  EXPECT_EQ(parse_duration("1.s"), 1s);
  EXPECT_EQ(parse_duration(".5s"), 500ms);
  EXPECT_EQ(parse_duration("9223372036854775807ns"), Duration::max());
  EXPECT_EQ(parse_duration("-9223372036854775808ns"), Duration::min());
  EXPECT_EQ(parse_duration("-9223372036854775808.9ns"), Duration::min());
  EXPECT_FALSE(parse_duration("9223372036854775807.999999999999999999ns"));
  EXPECT_FALSE(parse_duration("9223372036854775808ns"));
  EXPECT_FALSE(parse_duration("-9223372036854775809ns"));
  EXPECT_FALSE(parse_duration("1"));
  EXPECT_FALSE(parse_duration(""));
  EXPECT_FALSE(parse_duration(".s"));
  EXPECT_FALSE(parse_duration("-.s"));
  EXPECT_FALSE(parse_duration("1e2s"));
}

struct Script : TransitionClient {
  int overload = 0;
  int busy = 0;
  int errors = 0;
  bool missing = false;
  bool no_snapshot = false;
  bool reply_discovered = false;
  Items calls;

  Result<TransitionResponse> discover(const TransitionRequest& req, Duration timeout,
                                      std::stop_token) override {
    EXPECT_EQ(timeout, 1s);
    EXPECT_TRUE(req.target_storage_class.empty());
    EXPECT_EQ(req.job_id, "ramp-w0-3666-disc");
    if (errors-- > 0) {
      return fail(ErrorKind::kTransient, "offline");
    }
    TransitionResponse response;
    response.outcome = missing          ? Outcome::kNotFound
                       : overload-- > 0 ? Outcome::kOverloaded
                                        : Outcome::kDiscovered;
    if (!no_snapshot) {
      response.snapshot = ObjectSnapshot{1789203252479380042ULL, 0, 0, "STANDARD", true, true};
    }
    return response;
  }

  Result<TransitionResponse> transition(const TransitionRequest& req, Duration timeout,
                                        std::stop_token) override {
    EXPECT_EQ(timeout, 1s);
    EXPECT_EQ(req.target_storage_class, "COLD");
    calls.push_back(req);
    if (errors-- > 0) {
      return fail(ErrorKind::kUnknownOutcome, "offline");
    }
    TransitionResponse response;
    response.outcome = reply_discovered ? Outcome::kDiscovered
                       : busy-- > 0     ? Outcome::kBusy
                                        : Outcome::kCompleted;
    response.snapshot = ObjectSnapshot{0, 0, 1048576, "COLD", true, true};
    return response;
  }
};

struct RampRunner : testing::Test {
  Script client;
  FakeClock clock{WallTime{}};
  Runner runner{client, clock, 1s, true, [](Duration d) { return d; }};
  TransitionRequest item = load(kLine).value().front();
};

TEST_F(RampRunner, RejectsZeroConcurrency) { EXPECT_FALSE(runner.run(0, {item})); }

TEST_F(RampRunner, StopsAtDiscoveryFailures) {
  client.missing = true;
  EXPECT_EQ(runner.process(0, item).final, "DISCOVER_NOT_FOUND");
  client.missing = false;
  client.no_snapshot = true;
  EXPECT_EQ(runner.process(0, item).final, "DISCOVER_NO_SNAPSHOT");
  client.errors = 11;
  auto result = runner.process(0, item);
  EXPECT_EQ(result.final, "DISCOVER_TRANSPORT_EXHAUSTED");
  EXPECT_EQ(result.discovers, 11);
  EXPECT_EQ(result.discover_errors, 11);
  EXPECT_TRUE(client.calls.empty());
}

TEST_F(RampRunner, RetainsDiscoveredMtimeAcrossRetries) {
  client.overload = 2;
  client.busy = 1;
  auto result = runner.process(0, item);
  EXPECT_EQ(result.discovers, 3);
  EXPECT_EQ(result.final, "COMPLETED");
  ASSERT_EQ(client.calls.size(), 2U);
  for (const auto& request : client.calls) {
    EXPECT_EQ(request.expected_mtime_ns, 1789203252479380042ULL);
  }
}

TEST_F(RampRunner, IncludesBusyBackoffInItemLatency) {
  runner.discover_first = false;
  client.busy = 3;
  auto result = runner.process(0, item);
  EXPECT_EQ(result.discovers, 0);
  ASSERT_EQ(client.calls.size(), 4U);
  EXPECT_FALSE(client.calls.front().expected_mtime_ns);
  EXPECT_EQ(result.replies.size(), 4U);
  EXPECT_EQ(result.final, "COMPLETED");
  EXPECT_EQ(result.bytes, 1048576U);
  EXPECT_EQ(result.latency, 700ms);
  auto summary = aggregate({result}, result.latency);
  EXPECT_EQ(summary.finals.at("COMPLETED"), 1);
}

TEST_F(RampRunner, ExcludesTransportErrorsFromLatencySamples) {
  runner.discover_first = false;
  client.errors = 2;
  auto result = runner.process(0, item);
  EXPECT_EQ(result.final, "COMPLETED");
  EXPECT_EQ(client.calls.size(), 3U);
  EXPECT_EQ(result.transition_errors, 2);
  EXPECT_EQ(result.replies.size(), 1U);
}

TEST_F(RampRunner, ExhaustsRetriesAndClampsBackoff) {
  client.overload = 11;
  auto disc = runner.process(0, item);
  EXPECT_EQ(disc.final, "DISCOVER_RETRIES_EXHAUSTED");
  EXPECT_EQ(disc.discovers, 11);
  EXPECT_EQ(disc.latency, 100ms + 200ms + 400ms + 800ms + 1600ms + 3200ms + 4 * 5000ms);
  runner.discover_first = false;
  client.errors = 11;
  auto transport = runner.process(0, item);
  EXPECT_EQ(transport.final, "TRANSPORT_EXHAUSTED");
  EXPECT_EQ(transport.transition_errors, 11);
  client.busy = 11;
  auto busy = runner.process(0, item);
  EXPECT_EQ(busy.final, "RETRIES_EXHAUSTED_BUSY");
  EXPECT_EQ(busy.replies.size(), 11U);
  client.busy = 0;
  client.reply_discovered = true;
  EXPECT_EQ(runner.process(0, item).final, "PROTOCOL_ERROR");
}

TEST(RampSummary, JsonPreservesFieldOrderAndNullPercentiles) {
  auto text = aggregate({}, 0s).json();
  ASSERT_TRUE(text);
  const std::vector<std::string> expected_keys = {
      "items_total",
      "items_by_final",
      "discover_attempts",
      "transition_attempts",
      "transition_attempts_by_outcome",
      "transport_errors",
      "completed_objects_per_sec",
      "finished_items_per_sec",
      "transition_attempts_per_sec",
      "completed_logical_bytes",
      "completed_logical_mib_per_sec",
      "transition_attempt_latency_p50_us",
      "transition_attempt_latency_p95_us",
      "transition_attempt_latency_p99_us",
      "item_latency_p50_us",
      "item_latency_p95_us",
      "item_latency_p99_us",
      "completed_item_latency_p50_us",
      "completed_item_latency_p95_us",
      "completed_item_latency_p99_us",
      "elapsed_us",
  };
  std::size_t pos = 0;
  for (const auto& key : expected_keys) {
    auto found = text->find("\"" + key + "\":", pos);
    ASSERT_NE(found, std::string::npos) << "missing or out-of-order key: " << key;
    pos = found + key.size() + 3;
  }
  auto parsed = nlohmann::json::parse(*text);
  EXPECT_TRUE(parsed.at("transition_attempt_latency_p50_us").is_null());
  EXPECT_TRUE(parsed.at("item_latency_p99_us").is_null());
  EXPECT_TRUE(parsed.at("completed_item_latency_p95_us").is_null());
  EXPECT_EQ(parsed.at("transport_errors").at("discover"), 0);
  EXPECT_EQ(parsed.at("transport_errors").at("transition"), 0);
}

TEST(RampSummary, UsesNearestRank) {
  EXPECT_FALSE(aggregate({}, 0s).items.p50);
  std::vector<ItemResult> rows(1);
  rows.front().latency = 42ms;
  EXPECT_EQ(aggregate(rows, 1s).items.p50, 42000);
  rows.resize(100);
  int n = 100;
  for (auto& row : rows) {
    row.latency = 1ms * n--;
  }
  auto summary = aggregate(rows, 1s);
  EXPECT_EQ(summary.items.p50, 50000);
  EXPECT_EQ(summary.items.p95, 95000);
  EXPECT_EQ(summary.items.p99, 99000);
  EXPECT_FALSE(summary.completed.p50);
}

TEST(RampSummary, SeparatesAttemptsFromFinalResults) {
  auto summary =
      aggregate({{"COMPLETED", 0, 0, 0, {{Outcome::kCompleted, 10ms}}, 10ms, 1048576},
                 {"ALREADY_IN_TARGET", 0, 0, 0, {{Outcome::kAlreadyInTarget, 5ms}}, 5ms, 0},
                 {"STALE", 0, 0, 0, {{Outcome::kStale, 6ms}}, 6ms, 0},
                 {"NOT_FOUND", 0, 0, 0, {{Outcome::kNotFound, 4ms}}, 4ms, 0},
                 {"TRANSPORT_EXHAUSTED", 0, 0, 11, {}, 50ms, 0}},
                100ms);
  EXPECT_EQ(summary.total, 5U);
  EXPECT_EQ(summary.finals.size(), 5U);
  EXPECT_EQ(summary.transitions, 15);
  EXPECT_EQ(summary.bytes, 1048576U);
  EXPECT_DOUBLE_EQ(summary.completed_rate, 10.0);
  EXPECT_EQ(summary.attempts.p50, 5000);
  EXPECT_EQ(summary.items.p50, 6000);
  EXPECT_EQ(summary.completed.p50, 10000);
}
}  // namespace
}  // namespace tiering::tools
