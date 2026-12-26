// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once
#include <sys/types.h>

#include <expected>
#include <filesystem>
#include <format>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "flags.h"
#include "tiering/algo/aggregate.h"
#include "tiering/algo/artifact.h"
#include "tiering/algo/config.h"
#include "tiering/algo/cost.h"
#include "tiering/algo/recency.h"
#include "tiering/error.h"
#include "tiering/policy.h"

namespace tiering::algo::cli {
using Path = std::filesystem::path;

struct Inputs {
  Experiment exp;
  SizeCategory category;
  CostModel model;
  Policy policy;
  Dataset data;
  Windows windows;
  std::vector<std::string> tiers;
};

std::unexpected<Error> context(std::string_view prefix, const Error& error);
std::string quote(const std::string& text);
Result<Policy> load_base(const Path& path);
Result<Experiment> experiment(const Path& path, std::string_view prefix);
Result<Inputs> select(const tools::Flags& flags, std::string_view prefix);
Result<void> load_data(Inputs& in, std::string_view command);
Result<RecencyConfig> parse_recency(const tools::Flags& flags, const std::string& prefix);
Result<void> check_category(const Category& got, const SizeCategory& want, std::string_view name);
Result<void> write_text(const Path& path, std::string_view text, mode_t mode = 0600);

template <class T>
Result<T> read_input(const Path& path, std::string_view schema, std::string_view name,
                     const SizeCategory& category, std::string_view prefix = "failed to read ") {
  auto value = read_artifact<T>(path, schema);
  if (!value) {
    return context(std::format("{}{}", prefix, name), value.error());
  }
  if (auto ok = check_category(value->category, category, name); !ok) {
    return std::unexpected(ok.error());
  }
  return value;
}

Result<OPTData> compute_opt(const Inputs& in, const Path& out);
Result<SweepData> compute_sweep(const Inputs& in, const OPTData& opt, std::span<const double> grid,
                                const Path& out);
Result<RecencyData> compute_recency(const Inputs& in, const OPTData& opt, const RecencyConfig& cfg);
Result<void> opt(int argc, char** argv);
Result<void> sweep(int argc, char** argv);
Result<void> simulate(int argc, char** argv);
Result<void> propose_policy(int argc, char** argv);
Result<void> recency(int argc, char** argv);
Result<void> run(int argc, char** argv);
Result<void> report(int argc, char** argv);
}  // namespace tiering::algo::cli
