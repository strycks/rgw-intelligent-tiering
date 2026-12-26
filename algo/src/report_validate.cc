// SPDX-License-Identifier: LGPL-2.1-or-later
#include <cstddef>
#include <expected>
#include <filesystem>
#include <format>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "report_internal.h"
#include "tiering/algo/artifact.h"
#include "tiering/algo/config.h"
#include "tiering/error.h"
#include "tiering/file_io.h"
#include "tiering/policy.h"
#include "tiering/policy_json.h"
#include "tiering/strict_json.h"

namespace tiering::algo::report_detail {
namespace {

bool same_category(const Category& a, const SizeCategory& b) noexcept {
  return a.name == b.name && a.size_bytes == b.size_bytes;
}

bool same_windows(const OPTWindows& a, const OPTWindows& b) noexcept {
  return a.train_start == b.train_start && a.split == b.split && a.end == b.end;
}

Result<void> check_categories_dir(const std::filesystem::path& cat_dir,
                                  const std::vector<SizeCategory>& categories) {
  std::error_code ec;
  std::set<std::string> actual_dirs;
  for (std::filesystem::directory_iterator it(cat_dir, ec), end; !ec && it != end;
       it.increment(ec)) {
    // A link to a directory does not count: a run directory must be self-contained.
    std::error_code st_ec;
    if (it->symlink_status(st_ec).type() == std::filesystem::file_type::directory) {
      actual_dirs.insert(it->path().filename().string());
    }
  }
  if (ec) {
    return fail(ErrorKind::kPermanent,
                std::format("read categories dir {}: {}", cat_dir.string(), ec.message()),
                ec.value());
  }

  std::set<std::string> expected_cats;
  for (const auto& c : categories) {
    expected_cats.insert(c.name);
  }
  if (actual_dirs.size() != expected_cats.size()) {
    return fail(ErrorKind::kInvalid,
                std::format("categories directory count mismatch: found {}, expected {}",
                            actual_dirs.size(), expected_cats.size()));
  }
  for (const auto& name : expected_cats) {
    if (!actual_dirs.contains(name)) {
      return fail(ErrorKind::kInvalid, std::format("missing category directory for \"{}\"", name));
    }
  }
  for (const auto& name : actual_dirs) {
    if (!expected_cats.contains(name)) {
      return fail(ErrorKind::kInvalid, std::format("unexpected category directory \"{}\"", name));
    }
  }
  return {};
}

Result<std::string> read_and_check_proposed_policy(const std::filesystem::path& pol_path,
                                                   const std::string& cat_name,
                                                   const ManifestData& manifest,
                                                   const CandidateB& full_chosen) {
  const auto pol_bytes = read_file(pol_path);
  if (!pol_bytes) {
    return fail(pol_bytes.error().kind,
                std::format("category {}: read proposed_policy.json: {}", cat_name,
                            pol_bytes.error().message),
                pol_bytes.error().code);
  }
  const auto pol_doc = parse_strict_json(*pol_bytes, /*allow_null=*/false);
  if (!pol_doc) {
    return fail(pol_doc.error().kind,
                std::format("category {}: decode proposed_policy.json: {}", cat_name,
                            pol_doc.error().message),
                pol_doc.error().code);
  }
  const auto prop_pol = parse_policy(*pol_doc);
  if (!prop_pol) {
    return fail(prop_pol.error().kind,
                std::format("category {}: decode proposed_policy.json: {}", cat_name,
                            prop_pol.error().message),
                prop_pol.error().code);
  }
  if (auto ok = validate_policy(*prop_pol); !ok) {
    return fail(ok.error().kind,
                std::format("category {}: proposed_policy.json validation failed: {}", cat_name,
                            ok.error().message),
                ok.error().code);
  }

  const std::size_t tier_count = manifest.tiers.size();
  if (prop_pol->tiers.size() != tier_count) {
    return fail(ErrorKind::kInvalid,
                std::format("category {}: proposed_policy tier count {} != manifest {}", cat_name,
                            prop_pol->tiers.size(), tier_count));
  }
  for (std::size_t j = 0; j < tier_count; ++j) {
    const auto& t = prop_pol->tiers[j];
    if (t.storage_class != manifest.tiers[j]) {
      return fail(ErrorKind::kInvalid,
                  std::format("category {}: proposed_policy tier {} storage_class \"{}\" != "
                              "manifest \"{}\"",
                              cat_name, j, t.storage_class, manifest.tiers[j]));
    }
    if (j + 1 < tier_count) {
      if (t.min_score != full_chosen.theta[j]) {
        return fail(ErrorKind::kInvalid,
                    std::format("category {}: tier {} min_score {} != chosen {}", cat_name, j,
                                t.min_score, full_chosen.theta[j]));
      }
    } else if (t.min_score != 0.0) {
      return fail(ErrorKind::kInvalid,
                  std::format("category {}: final tier min_score {} != 0", cat_name, t.min_score));
    }
  }
  if (prop_pol->ewma_alpha != full_chosen.alpha) {
    return fail(ErrorKind::kInvalid,
                std::format("category {}: proposed_policy alpha {} != chosen {}", cat_name,
                            prop_pol->ewma_alpha, full_chosen.alpha));
  }
  if (prop_pol->min_object_size_bytes != full_chosen.min_object_size_bytes) {
    return fail(
        ErrorKind::kInvalid,
        std::format("category {}: proposed_policy min_object_size_bytes {} != chosen {}", cat_name,
                    prop_pol->min_object_size_bytes, full_chosen.min_object_size_bytes));
  }
  if (prop_pol->defer_days != manifest.base_defer_days) {
    return fail(ErrorKind::kInvalid,
                std::format("category {}: defer_days {} != manifest base {}", cat_name,
                            prop_pol->defer_days, manifest.base_defer_days));
  }
  if (prop_pol->max_eval_horizon_days != manifest.base_max_eval_horizon_days) {
    return fail(ErrorKind::kInvalid,
                std::format("category {}: max_eval_horizon_days {} != manifest base {}", cat_name,
                            prop_pol->max_eval_horizon_days, manifest.base_max_eval_horizon_days));
  }
  return *pol_bytes;
}

Result<CategoryArtifacts> load_category(const std::filesystem::path& c_dir, const SizeCategory& cat,
                                        const ManifestData& manifest,
                                        const TraceSummaryData& trace_summary) {
  auto opt = read_artifact<OPTData>(c_dir / "opt.json", kSchemaOptV3);
  if (!opt) {
    return fail(opt.error().kind,
                std::format("category {} read opt.json: {}", cat.name, opt.error().message),
                opt.error().code);
  }
  auto sweep = read_artifact<SweepData>(c_dir / "sweep.json", kSchemaSweepV3);
  if (!sweep) {
    return fail(sweep.error().kind,
                std::format("category {} read sweep.json: {}", cat.name, sweep.error().message),
                sweep.error().code);
  }
  auto full = read_artifact<FullData>(c_dir / "full.json", kSchemaFullV3);
  if (!full) {
    return fail(full.error().kind,
                std::format("category {} read full.json: {}", cat.name, full.error().message),
                full.error().code);
  }
  auto proposal = read_artifact<ProposalData>(c_dir / "proposal.json", kSchemaProposalV2);
  if (!proposal) {
    return fail(
        proposal.error().kind,
        std::format("category {} read proposal.json: {}", cat.name, proposal.error().message),
        proposal.error().code);
  }

  for (const auto* art_cat :
       {&opt->category, &sweep->category, &full->category, &proposal->category}) {
    if (!same_category(*art_cat, cat)) {
      return fail(
          ErrorKind::kInvalid,
          std::format("category {} mismatch in artifact: got {} ({}), want {} ({})", cat.name,
                      art_cat->name, art_cat->size_bytes, cat.name, cat.size_bytes));
    }
  }
  if (opt->tiers != manifest.tiers || sweep->tiers != manifest.tiers ||
      full->tiers != manifest.tiers) {
    return fail(ErrorKind::kInvalid,
                std::format("category {}: tiers mismatch with manifest", cat.name));
  }
  if (opt->initial_tier != manifest.tiers[0] || sweep->initial_tier != manifest.tiers[0] ||
      full->initial_tier != manifest.tiers[0]) {
    return fail(ErrorKind::kInvalid,
                std::format("category {}: initial_tier mismatch with manifest tiers[0]", cat.name));
  }
  for (const auto* w : {&opt->windows, &sweep->windows, &full->windows}) {
    if (!same_windows(*w, trace_summary.windows)) {
      return fail(
          ErrorKind::kInvalid,
          std::format("category {}: windows mismatch with trace_summary.windows", cat.name));
    }
  }

  std::map<std::string, std::size_t> full_ids;
  const CandidateB* baseline_cand = nullptr;
  for (std::size_t idx = 0; idx < full->candidates.size(); ++idx) {
    const auto& c = full->candidates[idx];
    if (!full_ids.emplace(c.id, idx).second) {
      return fail(ErrorKind::kInvalid,
                  std::format("category {}: duplicate candidate ID \"{}\" in full.candidates",
                              cat.name, c.id));
    }
    if (c.is_baseline) {
      if (baseline_cand != nullptr) {
        return fail(
            ErrorKind::kInvalid,
            std::format("category {}: multiple baseline candidates in full.candidates", cat.name));
      }
      baseline_cand = &c;
    }
  }
  if (baseline_cand == nullptr) {
    return fail(ErrorKind::kInvalid,
                std::format("category {}: no baseline candidate in full.candidates", cat.name));
  }

  for (const auto& a : sweep->alphas) {
    bool found = false;
    for (const auto& k : a.kept) {
      if (k.id == a.theta_star_id) {
        found = true;
        break;
      }
    }
    if (!found) {
      return fail(ErrorKind::kInvalid,
                  std::format("category {}: alpha {}: theta_star_id \"{}\" not in kept", cat.name,
                              fmt_float_g6(a.alpha), a.theta_star_id));
    }
  }
  for (const auto& tk : sweep->top_k) {
    if (tk.min_object_size_bytes != 0) {
      return fail(ErrorKind::kInvalid,
                  std::format("category {}: sweep.top_k candidate \"{}\" has m = {}, want 0",
                              cat.name, tk.id, tk.min_object_size_bytes));
    }
    const auto it = full_ids.find(tk.id);
    if (it == full_ids.end()) {
      return fail(
          ErrorKind::kInvalid,
          std::format("category {}: sweep.top_k candidate \"{}\" not found in full.candidates",
                      cat.name, tk.id));
    }
    if (full->candidates[it->second].min_object_size_bytes != 0) {
      return fail(
          ErrorKind::kInvalid,
          std::format("category {}: sweep.top_k candidate \"{}\" in full has m = {}, want 0",
                      cat.name, tk.id, full->candidates[it->second].min_object_size_bytes));
    }
  }

  if (proposal->baseline_id != baseline_cand->id) {
    return fail(ErrorKind::kInvalid,
                std::format("category {}: proposal.baseline_id \"{}\" != full baseline \"{}\"",
                            cat.name, proposal->baseline_id, baseline_cand->id));
  }
  for (const auto& pid : proposal->pareto) {
    if (!full_ids.contains(pid)) {
      return fail(ErrorKind::kInvalid,
                  std::format("category {}: pareto candidate \"{}\" not in full.candidates",
                              cat.name, pid));
    }
  }
  const std::size_t tier_count = manifest.tiers.size();
  for (std::size_t i = 0; i < proposal->top_violators.size(); ++i) {
    const auto& tv = proposal->top_violators[i];
    if (!full_ids.contains(tv.id)) {
      return fail(
          ErrorKind::kInvalid,
          std::format("category {}: top_violator \"{}\" not in full.candidates", cat.name, tv.id));
    }
    if (auto ok = validate_window_metrics(tv.train, tier_count, MetricsLayer::kB,
                                          std::format("proposal.top_violators[{}].train", i));
        !ok) {
      return fail(ok.error().kind, std::format("category {}: {}", cat.name, ok.error().message),
                  ok.error().code);
    }
  }

  const auto pol_path = c_dir / "proposed_policy.json";
  std::string pol_bytes;
  if (proposal->status == "FEASIBLE") {
    if (!proposal->chosen_id.has_value() || !proposal->chosen.has_value()) {
      return fail(
          ErrorKind::kInvalid,
          std::format("category {}: status FEASIBLE but chosen_id or chosen is nil", cat.name));
    }
    const std::string chosen_id_str = proposal->chosen_id.value_or("");
    const auto chosen_it = full_ids.find(chosen_id_str);
    if (chosen_it == full_ids.end()) {
      return fail(ErrorKind::kInvalid,
                  std::format("category {}: chosen_id \"{}\" not in full.candidates", cat.name,
                              chosen_id_str));
    }
    const CandidateB& full_chosen = full->candidates[chosen_it->second];
    if (full_chosen != proposal->chosen.value_or(CandidateB{})) {
      return fail(
          ErrorKind::kInvalid,
          std::format("category {}: proposal.chosen mismatch with full candidate", cat.name));
    }
    if (!full_chosen.feasible) {
      return fail(ErrorKind::kInvalid,
                  std::format("category {}: chosen candidate \"{}\" is not feasible", cat.name,
                              full_chosen.id));
    }
    auto read_pol = read_and_check_proposed_policy(pol_path, cat.name, manifest, full_chosen);
    if (!read_pol) {
      return std::unexpected(read_pol.error());
    }
    pol_bytes = std::move(*read_pol);
  } else if (proposal->status == "NO_FEASIBLE_CANDIDATE") {
    if (proposal->chosen_id.has_value() || proposal->chosen.has_value() ||
        proposal->chosen_gap.has_value()) {
      return fail(
          ErrorKind::kInvalid,
          std::format("category {}: status NO_FEASIBLE_CANDIDATE but chosen fields are not null",
                      cat.name));
    }
    for (const auto& c : full->candidates) {
      if (c.feasible) {
        return fail(
            ErrorKind::kInvalid,
            std::format("category {}: status NO_FEASIBLE_CANDIDATE but found feasible candidate {}",
                        cat.name, c.id));
      }
    }
    const auto exists = stat_optional(pol_path);
    if (!exists) {
      return fail(exists.error().kind,
                  std::format("category {}: stat proposed_policy.json: {}", cat.name,
                              exists.error().message),
                  exists.error().code);
    }
    if (*exists) {
      return fail(ErrorKind::kInvalid,
                  std::format("category {}: proposed_policy.json exists when NO_FEASIBLE_CANDIDATE",
                              cat.name));
    }
  } else {
    return fail(ErrorKind::kInvalid, std::format("category {}: invalid proposal status \"{}\"",
                                                 cat.name, proposal->status));
  }

  std::optional<RecencyData> rec_data;
  const auto rec_path = c_dir / "recency.json";
  const auto exists_rec = stat_optional(rec_path);
  if (!exists_rec) {
    return fail(
        exists_rec.error().kind,
        std::format("category {}: stat recency.json: {}", cat.name, exists_rec.error().message),
        exists_rec.error().code);
  }
  if (*exists_rec) {
    auto rec = read_artifact<RecencyData>(rec_path, kSchemaRecencyV1);
    if (!rec) {
      return fail(rec.error().kind,
                  std::format("category {}: read recency.json: {}", cat.name, rec.error().message),
                  rec.error().code);
    }
    if (rec->category != opt->category) {
      return fail(ErrorKind::kInvalid,
                  std::format("category {}: recency category mismatch: got {} ({}), opt {} ({})",
                              cat.name, rec->category.name, rec->category.size_bytes,
                              opt->category.name, opt->category.size_bytes));
    }
    if (rec->tiers != opt->tiers) {
      return fail(ErrorKind::kInvalid,
                  std::format("category {}: recency tiers mismatch with opt", cat.name));
    }
    if (rec->initial_tier != opt->initial_tier) {
      return fail(ErrorKind::kInvalid,
                  std::format("category {}: recency initial_tier \"{}\" != opt \"{}\"", cat.name,
                              rec->initial_tier, opt->initial_tier));
    }
    if (!same_windows(rec->windows, opt->windows)) {
      return fail(ErrorKind::kInvalid,
                  std::format("category {}: recency windows mismatch with opt", cat.name));
    }
    rec_data = std::move(*rec);
  }

  return CategoryArtifacts{
      .cat = cat,
      .opt = std::move(*opt),
      .sweep = std::move(*sweep),
      .full = std::move(*full),
      .proposal = std::move(*proposal),
      .recency = std::move(rec_data),
      .pol_bytes = std::move(pol_bytes),
  };
}

}  // namespace

Result<LoadedRunArtifacts> load_and_validate_run(const std::filesystem::path& run_dir) {
  auto manifest = read_artifact<ManifestData>(run_dir / "manifest.json", kSchemaManifestV4);
  if (!manifest) {
    return fail(manifest.error().kind,
                std::format("read manifest.json: {}", manifest.error().message),
                manifest.error().code);
  }
  auto trace_summary =
      read_artifact<TraceSummaryData>(run_dir / "trace_summary.json", kSchemaTraceSummaryV2);
  if (!trace_summary) {
    return fail(trace_summary.error().kind,
                std::format("read trace_summary.json: {}", trace_summary.error().message),
                trace_summary.error().code);
  }
  auto payback = read_artifact<PaybackData>(run_dir / "payback.json", kSchemaPaybackV2);
  if (!payback) {
    return fail(payback.error().kind, std::format("read payback.json: {}", payback.error().message),
                payback.error().code);
  }

  auto res_exp = resolved_experiment(*manifest);
  if (!res_exp) {
    return fail(res_exp.error().kind,
                std::format("manifest.experiment_resolved: {}", res_exp.error().message),
                res_exp.error().code);
  }
  if (res_exp->size_categories.empty()) {
    return fail(ErrorKind::kInvalid, "manifest has no size_categories");
  }

  const auto cat_dir = run_dir / "categories";
  if (auto ok = check_categories_dir(cat_dir, res_exp->size_categories); !ok) {
    return std::unexpected(ok.error());
  }

  std::vector<CategoryArtifacts> cats;
  cats.reserve(res_exp->size_categories.size());
  std::size_t rec_count = 0;
  for (const auto& cat : res_exp->size_categories) {
    auto loaded = load_category(cat_dir / cat.name, cat, *manifest, *trace_summary);
    if (!loaded) {
      return std::unexpected(loaded.error());
    }
    if (loaded->recency.has_value()) {
      ++rec_count;
    }
    cats.push_back(std::move(*loaded));
  }

  if (rec_count > 0 && rec_count < cats.size()) {
    return fail(ErrorKind::kInvalid,
                std::format("partial recency artifacts: {} of {} categories have recency.json",
                            rec_count, cats.size()));
  }
  if (rec_count == cats.size() && cats.size() > 1) {
    const auto& first = cats[0].recency.value_or(RecencyData{});
    for (std::size_t i = 1; i < cats.size(); ++i) {
      const auto& cur = cats[i].recency.value_or(RecencyData{});
      if (cur.idle_days != first.idle_days) {
        return fail(ErrorKind::kInvalid,
                    std::format("idle_days mismatch between category {} and {}",
                                first.category.name, cur.category.name));
      }
      if (cur.min_object_size_bytes != first.min_object_size_bytes) {
        return fail(
            ErrorKind::kInvalid,
            std::format("min_object_size_bytes mismatch between category {} ({}) and {} ({})",
                        first.category.name, first.min_object_size_bytes, cur.category.name,
                        cur.min_object_size_bytes));
      }
    }
  }

  return LoadedRunArtifacts{
      .manifest = std::move(*manifest),
      .trace_summary = std::move(*trace_summary),
      .payback = std::move(*payback),
      .categories = std::move(cats),
      .recency_count = rec_count,
  };
}

}  // namespace tiering::algo::report_detail
