// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "tiering/error.h"
#include "tiering/policy.h"

namespace tiering::algo {

inline constexpr std::string_view kExpectedCostSchema = "rgw-tiering-algo/cost/v1";
inline constexpr double kGiBBytes = 1073741824.0;               // 2^30
inline constexpr std::int64_t kMaxIntPrice = 9007199254740992;  // 2^53

struct Media {
  std::int64_t io_per_gib = 0;

  bool operator==(const Media&) const = default;
};

struct CostTier {
  std::string ref_class;
  std::string media;
  std::int64_t ec_k = 0;
  std::int64_t ec_m = 0;
  std::int64_t storage_per_gib_day = 0;
  std::int64_t get_per_1000 = 0;
  std::int64_t put_per_1000 = 0;
  std::int64_t min_billable_bytes = 0;
  std::int64_t latency_ms = 0;

  bool operator==(const CostTier&) const = default;
};

struct TransitionCost {
  std::string from;
  std::string to;
  std::string kind;
  std::int64_t per_1000 = 0;

  bool operator==(const TransitionCost&) const = default;
};

struct EvaluationCost {
  std::int64_t per_job = 0;

  bool operator==(const EvaluationCost&) const = default;
};

struct PaybackRow {
  std::int64_t size_bytes = 0;
  std::string size_label;
  std::string from_tier;
  std::string to_tier;
  double move_cost = 0.0;
  double move_cost_per_gib = 0.0;
  double daily_saving = 0.0;
  // +infinity when daily_saving <= 0; callers handling JSON encoding decide how to represent it.
  double payback_days = 0.0;
};

class CostModel {
 public:
  std::string schema;
  bool example = false;
  std::string source;
  std::string unit;
  std::string unit_note;
  std::map<std::string, Media> media;
  std::map<std::string, CostTier> tiers;
  std::vector<TransitionCost> transitions;
  EvaluationCost evaluation;

  // Recomputes derived per-GiB I/O and transition lookup tables from the public fields.
  void init_derived();

  // Physical read cost in cu per logical GiB.
  double read_per_gib(std::string_view tier) const noexcept;

  // Physical write cost in cu per logical GiB.
  double write_per_gib(std::string_view tier) const noexcept;

  // Daily storage cost for an object of size_bytes in tier.
  double storage_cost(std::int64_t size_bytes, std::string_view tier) const noexcept;

  // Access cost for count reads of an object of size_bytes in tier.
  double access_cost(std::int64_t size_bytes, std::string_view tier,
                     std::uint32_t count) const noexcept;

  // Combined storage and access cost for a single day.
  double day_cost(std::int64_t size_bytes, std::string_view tier,
                  std::uint32_t count) const noexcept;

  // Transition cost from from_tier to to_tier for an object of size_bytes.
  double move_cost(std::int64_t size_bytes, std::string_view from_tier,
                   std::string_view to_tier) const noexcept;

  // Transition cost and payback analysis across the standard sizes and downward tier pairs.
  std::vector<PaybackRow> payback_table() const;

 private:
  std::map<std::string, double, std::less<>> read_per_gib_;
  std::map<std::string, double, std::less<>> write_per_gib_;
  std::map<std::string, std::map<std::string, std::int64_t, std::less<>>, std::less<>>
      trans_per_1000_;
};

// Validates a CostModel's schema, field bounds, media references and transition matrix.
Result<void> validate_cost_model(const CostModel& model);

// Verifies that the cost model's tier names match the policy's storage classes exactly.
Result<void> validate_against_policy(const CostModel& model, const Policy& policy);

// Strictly parses, validates and initializes a cost/v1 JSON document.
Result<CostModel> parse_cost_model(std::string_view text);

// Reads, parses, validates and initializes a cost/v1 JSON file from disk.
Result<CostModel> load_cost_model(const std::filesystem::path& path);

}  // namespace tiering::algo
