// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/algo/recency.h"

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <format>
#include <iostream>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>

#include "cli.h"
#include "flags.h"
#include "tiering/algo/artifact.h"
#include "tiering/algo/config.h"
#include "tiering/algo/fast.h"
#include "tiering/error.h"

namespace tiering::algo::cli {
namespace {
Result<std::int64_t> parse_day(const std::string& part) {
  if (part.find_first_of(" \t\r\n") != std::string::npos) {
    return fail(ErrorKind::kInvalid, "contains whitespace: " + quote(part));
  }
  std::string_view digits = part;
  if (digits.starts_with('+') && !digits.starts_with("+-")) {
    digits.remove_prefix(1);
  }
  std::int64_t value = 0;
  const auto start = digits.data();
  const auto end = start + digits.size();
  auto [ptr, ec] = std::from_chars(start, end, value);
  if (ec != std::errc{} || ptr != end) {
    return fail(ErrorKind::kInvalid,
                std::format("invalid integer {0}: strconv.ParseInt: parsing {0}: {1}", quote(part),
                            ec == std::errc::result_out_of_range ? "value out of range"
                                                                 : "invalid syntax"));
  }
  return value;
}

Result<void> check_opt(const Inputs& in, const OPTData& lower) {
  if (auto ok = check_category(lower.category, in.category, "opt.json"); !ok) {
    return ok;
  }
  if (lower.tiers.size() != in.tiers.size()) {
    return fail(ErrorKind::kInvalid, std::format("opt.json tiers count mismatch: got {}, want {}",
                                                 lower.tiers.size(), in.tiers.size()));
  }
  for (std::size_t i = 0; i < in.tiers.size(); ++i) {
    if (lower.tiers[i] != in.tiers[i]) {
      return fail(ErrorKind::kInvalid, std::format("opt.json tier mismatch at {}: got {}, want {}",
                                                   i, lower.tiers[i], in.tiers[i]));
    }
  }
  if (lower.initial_tier != in.tiers.front()) {
    return fail(ErrorKind::kInvalid, std::format("opt.json initial_tier mismatch: got {}, want {}",
                                                 lower.initial_tier, in.tiers.front()));
  }
  auto got = lower.windows;
  auto want = in.windows;
  if (got != OPTWindows{want.train_start, want.split, want.end}) {
    return fail(
        ErrorKind::kInvalid,
        std::format("opt.json windows mismatch: got [{},{},{}), want [{},{},{})", got.train_start,
                    got.split, got.end, want.train_start, want.split, want.end));
  }
  return {};
}
}  // namespace

Result<RecencyConfig> parse_recency(const tools::Flags& flags, const std::string& prefix) {
  const auto& days = flags.at(prefix + "idle-days").value;
  const auto error = "invalid --" + prefix + "idle-days";
  if (days.empty()) {
    return fail(ErrorKind::kInvalid, error + ": cannot be empty");
  }
  RecencyConfig cfg;
  cfg.min_object_size_bytes =
      flags.at(prefix + "min-size-bytes").integer.value_or(kDefaultMinObjectSizeBytes);
  std::size_t start = 0;
  while (true) {
    auto comma = days.find(',', start);
    auto value = parse_day(days.substr(start, comma - start));
    if (!value) {
      return context(error, value.error());
    }
    cfg.idle_days.push_back(*value);
    if (comma == std::string::npos) {
      break;
    }
    start = comma + 1;
  }
  return cfg;
}

Result<RecencyData> compute_recency(const Inputs& in, const OPTData& lower,
                                    const RecencyConfig& cfg) {
  if (auto ok = check_opt(in, lower); !ok) {
    return std::unexpected(ok.error());
  }
  auto replay = run_recency(in.data, in.model, in.tiers, 0, cfg, in.windows);
  if (!replay) {
    return context("run recency replay", replay.error());
  }
  auto objective = resolve_objective(in.exp, in.policy);
  if (!objective) {
    return context("resolve objective", objective.error());
  }
  RecencyData result;
  result.schema = kSchemaRecencyV1;
  result.category = lower.category;
  result.tiers = in.tiers;
  result.initial_tier = in.tiers.front();
  result.windows = lower.windows;
  result.idle_days = cfg.idle_days;
  result.min_object_size_bytes = cfg.min_object_size_bytes;
  result.train = std::move(replay->train);
  result.test = std::move(replay->test);
  std::tie(result.feasible, result.violation) = fast::check_feasibility(*objective, result.train);
  result.feasible_test = fast::check_feasibility(*objective, result.test).first;
  if (lower.train.total > 0) {
    result.train.ratio_to_opt = result.train.total / lower.train.total;
  }
  if (lower.test.total > 0) {
    result.test.ratio_to_opt = result.test.total / lower.test.total;
  }
  result.transitions = std::move(replay->transitions);
  result.final_tier_fraction = std::move(replay->final_tier_fraction);
  result.by_class = std::move(replay->by_class);
  if (auto ok = validate_artifact(result); !ok) {
    return context("validate recency data", ok.error());
  }
  return result;
}

Result<void> recency(int argc, char** argv) {
  tools::Flags flags{{"experiment", {"", "path to experiment.json"}},
                     {"category", {"", "size category name"}},
                     {"opt", {"", "path to opt.json"}},
                     {"out", {"", "output path for recency.json"}},
                     {"trace", {"", "optional path to trace file override"}},
                     {"idle-days", {"30,90", "comma-separated idle days"}},
                     {"min-size-bytes", {"131072", "min object size in bytes", "int"}}};
  if (auto ok = tools::parse_flags_checked(argc, argv, flags); !ok) {
    return ok;
  }
  if (flags.at("experiment").value.empty() || flags.at("category").value.empty() ||
      flags.at("opt").value.empty() || flags.at("out").value.empty()) {
    return fail(ErrorKind::kInvalid,
                "all of --experiment, --category, --opt, and --out must be specified");
  }
  auto cfg = parse_recency(flags, "");
  if (!cfg) {
    return std::unexpected(cfg.error());
  }
  auto in = select(flags, "");
  if (!in) {
    return std::unexpected(in.error());
  }
  const auto& out = flags.at("out").value;
  auto lower = read_artifact<OPTData>(flags.at("opt").value, kSchemaOptV3);
  if (!lower) {
    return context("read opt.json", lower.error());
  }
  if (auto ok = load_data(*in, "recency"); !ok) {
    return ok;
  }
  auto result = compute_recency(*in, *lower, *cfg);
  if (!result) {
    return std::unexpected(result.error());
  }
  if (auto ok = write_artifact(out, *result); !ok) {
    return context("write " + out, ok.error());
  }
  std::cerr << std::format("recency: category={} train_total={:.6g} test_total={:.6g}\n",
                           in->category.name, result->train.total, result->test.total);
  return {};
}
}  // namespace tiering::algo::cli
