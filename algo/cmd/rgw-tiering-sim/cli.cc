// SPDX-License-Identifier: LGPL-2.1-or-later
#include "cli.h"

#include <sys/types.h>

#include <expected>
#include <format>
#include <string>
#include <string_view>
#include <utility>

#include "artifact_codec.h"
#include "flags.h"
#include "tiering/algo/aggregate.h"
#include "tiering/algo/artifact.h"
#include "tiering/algo/config.h"
#include "tiering/algo/cost.h"
#include "tiering/algo/trace.h"
#include "tiering/error.h"
#include "tiering/file_io.h"
#include "tiering/go_json.h"
#include "tiering/policy.h"
#include "tiering/policy_json.h"
#include "tiering/strict_json.h"

namespace tiering::algo::cli {
std::unexpected<Error> context(std::string_view prefix, const Error& error) {
  return fail(error.kind, std::string(prefix) + ": " + error.message, error.code);
}

std::string quote(const std::string& text) {
  std::string out;
  go_json_append_string(out, text, false);
  return out;
}

Result<void> write_text(const Path& path, std::string_view text, mode_t mode) {
  return artifact_detail::write_file_atomic(path, text, {}, mode);
}

Result<Policy> load_base(const Path& path) {
  auto text = read_file(path);
  if (!text) {
    return context("read policy " + path.string(), text.error());
  }
  auto doc = parse_strict_json(*text);
  if (!doc) {
    return context("parse policy " + path.string(), doc.error());
  }
  auto policy = parse_policy(*doc);
  if (!policy) {
    return context("parse policy " + path.string(), policy.error());
  }
  if (auto ok = validate_policy(*policy); !ok) {
    return context("validate policy " + path.string(), ok.error());
  }
  return policy;
}

Result<Experiment> experiment(const Path& path, std::string_view prefix) {
  auto exp = load_experiment(path);
  if (!exp) {
    return context(std::string(prefix) + "load experiment", exp.error());
  }
  return exp;
}

Result<Inputs> select(const tools::Flags& flags, std::string_view prefix) {
  auto exp = experiment(flags.at("experiment").value, prefix);
  if (!exp) {
    return std::unexpected(exp.error());
  }
  auto trace = flags.find("trace");
  if (trace != flags.end() && !trace->second.value.empty()) {
    exp->resolved_trace = trace->second.value;
  }
  const auto& name = flags.at("category").value;
  for (const auto& cat : exp->size_categories) {
    if (cat.name == name) {
      Inputs result;
      result.category = cat;
      result.exp = std::move(*exp);
      return result;
    }
  }
  return fail(ErrorKind::kInvalid,
              "category " + quote(name) + " not found in experiment size_categories");
}

Result<void> check_category(const Category& got, const SizeCategory& want, std::string_view name) {
  if (got.name != want.name || got.size_bytes != want.size_bytes) {
    return fail(ErrorKind::kInvalid,
                std::format("{} category mismatch: got {} ({}), want {} ({})", name, got.name,
                            got.size_bytes, want.name, want.size_bytes));
  }
  return {};
}

Result<void> load_data(Inputs& in, std::string_view command) {
  const auto& exp = in.exp;
  const std::string prefix = command == "recency" ? "" : "failed to ";
  auto model = load_cost_model(exp.resolved_cost);
  if (!model) {
    return context(prefix + "load cost model", model.error());
  }
  auto policy = load_base(exp.resolved_base_policy);
  if (!policy) {
    return context(prefix + "load base policy", policy.error());
  }
  if (auto ok = validate_against_policy(*model, *policy); !ok) {
    return context(command == "simulate"  ? "cost model mismatch with base policy"
                   : command == "recency" ? "cost model mismatch with policy"
                                          : "cost model does not match policy",
                   ok.error());
  }
  auto trace = load_trace(exp.resolved_trace, exp.max_objects);
  const std::string dataset = command == "recency" ? "" : "failed to load dataset: ";
  if (!trace) {
    return context(dataset + "failed to load trace " + quote(exp.resolved_trace), trace.error());
  }
  auto data = build_dataset(*trace, in.category.size_bytes);
  if (!data) {
    return context(dataset + "failed to aggregate dataset", data.error());
  }
  auto windows = compute_windows(exp, data->meta);
  if (!windows) {
    return context(command == "simulate" ? "windows error" : "resolve windows", windows.error());
  }
  in.tiers.reserve(policy->tiers.size());
  for (const auto& tier : policy->tiers) {
    in.tiers.push_back(tier.storage_class);
  }
  in.policy = std::move(*policy);
  in.model = std::move(*model);
  in.data = std::move(*data);
  in.windows = *windows;
  return {};
}
}  // namespace tiering::algo::cli
