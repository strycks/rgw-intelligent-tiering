// SPDX-License-Identifier: LGPL-2.1-or-later
#include <sys/stat.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <format>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "artifact_codec.h"
#include "report_internal.h"
#include "tiering/algo/aggregate.h"
#include "tiering/algo/artifact.h"
#include "tiering/algo/config.h"
#include "tiering/algo/cost.h"
#include "tiering/algo/fast.h"
#include "tiering/algo/report.h"
#include "tiering/error.h"
#include "tiering/go_json.h"
#include "tiering/policy.h"

namespace tiering::algo {
namespace report_detail {

Result<bool> stat_optional(const std::filesystem::path& path) {
  struct stat st{};
  if (::stat(path.c_str(), &st) != 0) {
    const int err = errno;
    if (err == ENOENT) {
      return false;
    }
    return fail(ErrorKind::kPermanent, std::format("stat \"{}\": failed", path.string()), err);
  }
  return true;
}

Result<std::string> encode_policy_json(const Policy& policy) {
  GoJson::Array tiers;
  tiers.reserve(policy.tiers.size());
  for (const auto& t : policy.tiers) {
    GoJson::Array matches;
    matches.reserve(t.also_matches.size());
    for (const auto& m : t.also_matches) {
      matches.emplace_back(m);
    }
    GoJson::Object tier_obj;
    tier_obj.emplace_back("storage_class", t.storage_class);
    tier_obj.emplace_back("also_matches", GoJson::array(std::move(matches)));
    tier_obj.emplace_back("min_score", t.min_score);
    tiers.push_back(GoJson::object(std::move(tier_obj)));
  }

  GoJson::Object root;
  root.emplace_back("ewma_alpha", policy.ewma_alpha);
  root.emplace_back("tiers", GoJson::array(std::move(tiers)));
  root.emplace_back("min_object_size_bytes", policy.min_object_size_bytes);
  root.emplace_back("defer_days", policy.defer_days);
  root.emplace_back("max_eval_horizon_days", policy.max_eval_horizon_days);

  auto dumped = go_json_dump(GoJson::object(std::move(root)), /*indent=*/true,
                             /*escape_html=*/true);
  if (!dumped) {
    return std::unexpected(dumped.error());
  }
  dumped->push_back('\n');
  return std::move(*dumped);
}

}  // namespace report_detail

namespace {

double cold_ratio_zero(const CandidateB& c) noexcept {
  return c.train.cold_access_ratio.empty() ? 0.0 : c.train.cold_access_ratio[0];
}

template <typename ValueFn>
std::vector<double> compute_ranks(std::span<const CandidateB> items, ValueFn value_fn) {
  const std::size_t n = items.size();

  struct Pair {
    std::size_t idx = 0;
    double val = 0.0;
  };

  std::vector<Pair> pairs(n);
  for (std::size_t i = 0; i < n; ++i) {
    pairs[i] = Pair{.idx = i, .val = value_fn(items[i])};
  }
  std::stable_sort(pairs.begin(), pairs.end(),
                   [](const Pair& a, const Pair& b) { return a.val < b.val; });

  std::vector<double> ranks(n, 0.0);
  std::size_t i = 0;
  while (i < n) {
    std::size_t j = i + 1;
    while (j < n && pairs[j].val == pairs[i].val) {
      ++j;
    }
    // 1-based ranks from i+1 to j averaged for ties.
    const double avg_rank = static_cast<double>(i + 1 + j) / 2.0;
    for (std::size_t m = i; m < j; ++m) {
      ranks[pairs[m].idx] = avg_rank;
    }
    i = j;
  }
  return ranks;
}

std::optional<double> compute_pearson(std::span<const double> x, std::span<const double> y) {
  if (x.size() < 2 || x.size() != y.size()) {
    return std::nullopt;
  }
  const auto n = static_cast<double>(x.size());
  double sum_x = 0.0;
  double sum_y = 0.0;
  for (std::size_t i = 0; i < x.size(); ++i) {
    sum_x += x[i];
    sum_y += y[i];
  }
  const double mean_x = sum_x / n;
  const double mean_y = sum_y / n;

  double cov = 0.0;
  double var_x = 0.0;
  double var_y = 0.0;
  for (std::size_t i = 0; i < x.size(); ++i) {
    const double dx = x[i] - mean_x;
    const double dy = y[i] - mean_y;
    cov += dx * dy;
    var_x += dx * dx;
    var_y += dy * dy;
  }
  if (var_x <= 1e-12 || var_y <= 1e-12) {
    return std::nullopt;
  }
  return cov / std::sqrt(var_x * var_y);
}

}  // namespace

PaybackData generate_payback_data(const CostModel& cm, std::span<const std::string> tiers,
                                  std::span<const SizeCategory> categories) {
  std::vector<PaybackArtifactRow> rows;
  for (const auto& cat : categories) {
    const std::int64_t sz = cat.size_bytes;
    for (std::size_t a = 0; a < tiers.size(); ++a) {
      for (std::size_t b = a + 1; b < tiers.size(); ++b) {
        const std::string& from = tiers[a];
        const std::string& to = tiers[b];
        const double move_cost = cm.move_cost(sz, from, to);
        const double move_cost_per_gib = move_cost / (static_cast<double>(sz) / kGiBBytes);
        const double saving_per_day = cm.storage_cost(sz, from) - cm.storage_cost(sz, to);

        std::optional<double> payback_days;
        if (saving_per_day > 0.0) {
          payback_days = move_cost / saving_per_day;
        }
        rows.push_back(PaybackArtifactRow{
            .category = cat.name,
            .size_bytes = sz,
            .from = from,
            .to = to,
            .move_cost = move_cost,
            .move_cost_per_gib = move_cost_per_gib,
            .saving_per_day = saving_per_day,
            .payback_days = payback_days,
        });
      }
    }
  }
  return PaybackData{.schema = std::string(kSchemaPaybackV2), .rows = std::move(rows)};
}

Result<TraceSummaryData> generate_trace_summary(const Dataset& ds, const Windows& windows) {
  const auto n_objects = static_cast<std::int64_t>(ds.objects.size());
  const std::int64_t n_days = ds.config.n_days;

  std::map<std::string, std::int64_t> class_counts;
  std::map<std::string, std::int64_t> accesses_by_class;
  std::int64_t total_accesses = 0;
  std::int64_t warmup_accesses = 0;
  std::int64_t train_accesses = 0;
  std::int64_t test_accesses = 0;
  std::int64_t put_only_objects = 0;
  std::uint32_t max_daily_count = 0;

  for (const auto& obj : ds.objects) {
    const std::string cls = obj.label_class.empty() ? "unlabeled" : obj.label_class;
    class_counts[cls]++;

    const bool is_put_only =
        obj.accesses.size() == 1 && obj.accesses[0].day == 0 && obj.accesses[0].count == 1;
    if (is_put_only) {
      put_only_objects++;
    }

    for (const auto& acc : obj.accesses) {
      const auto cnt = static_cast<std::int64_t>(acc.count);
      total_accesses += cnt;
      accesses_by_class[cls] += cnt;
      if (acc.count > max_daily_count) {
        max_daily_count = acc.count;
      }

      const std::int64_t d = acc.day;
      if (d >= 0 && d < windows.train_start) {
        warmup_accesses += cnt;
      } else if (d >= windows.train_start && d < windows.split) {
        train_accesses += cnt;
      } else if (d >= windows.split && d < windows.end) {
        test_accesses += cnt;
      }
    }
  }

  std::int64_t sum_classes = 0;
  for (const auto& [cls, cnt] : class_counts) {
    (void)cls;
    sum_classes += cnt;
  }
  if (sum_classes != n_objects) {
    return fail(ErrorKind::kInvalid,
                std::format("trace summary invariant failed: sum(class_counts)={} != n_objects={}",
                            sum_classes, n_objects));
  }

  std::int64_t sum_accesses_by_class = 0;
  for (const auto& [cls, cnt] : accesses_by_class) {
    (void)cls;
    sum_accesses_by_class += cnt;
  }
  if (sum_accesses_by_class != total_accesses) {
    return fail(ErrorKind::kInvalid,
                std::format("trace summary invariant failed: sum(accesses_by_class)={} != "
                            "total_accesses={}",
                            sum_accesses_by_class, total_accesses));
  }

  const std::int64_t sum_windows = warmup_accesses + train_accesses + test_accesses;
  if (sum_windows != total_accesses) {
    return fail(
        ErrorKind::kInvalid,
        std::format("trace summary invariant failed: warmup({})+train({})+test({})={} != "
                    "total_accesses={}",
                    warmup_accesses, train_accesses, test_accesses, sum_windows, total_accesses));
  }

  return TraceSummaryData{
      .schema = std::string(kSchemaTraceSummaryV2),
      .n_objects = n_objects,
      .n_days = n_days,
      .windows =
          OPTWindows{
              .train_start = windows.train_start, .split = windows.split, .end = windows.end},
      .total_accesses = total_accesses,
      .accesses_by_window =
          AccessesByWindow{
              .warmup = warmup_accesses, .train = train_accesses, .test = test_accesses},
      .class_counts = std::move(class_counts),
      .accesses_by_class = std::move(accesses_by_class),
      .put_only_objects = put_only_objects,
      .max_daily_count = max_daily_count,
  };
}

Result<ProposalResult> propose(const Experiment* exp, const FullData& full,
                               const Policy& base_policy) {
  if (full.candidates.empty()) {
    return fail(ErrorKind::kInvalid, "no candidates in full simulation output");
  }

  std::vector<CandidateB> cands = full.candidates;
  std::stable_sort(cands.begin(), cands.end(),
                   [](const CandidateB& a, const CandidateB& b) { return fast::better(a, b); });

  std::string baseline_id;
  for (const auto& c : full.candidates) {
    if (c.is_baseline) {
      baseline_id = c.id;
      break;
    }
  }
  if (baseline_id.empty()) {
    baseline_id = full.candidates[0].id;
  }

  std::string status;
  std::optional<std::string> chosen_id;
  std::optional<CandidateB> chosen_copy;
  std::optional<ChosenGap> chosen_gap;
  std::vector<ViolatorItem> top_violators;
  std::optional<Policy> prop_pol;

  if (cands[0].feasible) {
    status = "FEASIBLE";
    const CandidateB& best = cands[0];
    chosen_id = best.id;
    chosen_copy = best;
    chosen_gap = ChosenGap{.train_total = best.train.total, .test_total = best.test.total};

    Policy p = base_policy;
    p.ewma_alpha = best.alpha;
    p.min_object_size_bytes = best.min_object_size_bytes;
    p.defer_days = base_policy.defer_days;
    p.max_eval_horizon_days = base_policy.max_eval_horizon_days;

    if (!p.tiers.empty()) {
      const std::size_t n_tiers = p.tiers.size();
      for (std::size_t i = 0; i + 1 < n_tiers && i < best.theta.size(); ++i) {
        p.tiers[i].min_score = best.theta[i];
      }
      p.tiers[n_tiers - 1].min_score = 0.0;
    }

    if (auto ok = validate_policy(p); !ok) {
      return fail(ErrorKind::kInvalid,
                  std::format("proposed policy failed validation: {}", ok.error().message),
                  ok.error().code);
    }
    prop_pol = std::move(p);
  } else {
    status = "NO_FEASIBLE_CANDIDATE";
    const std::size_t count = std::min<std::size_t>(5, cands.size());
    top_violators.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
      top_violators.push_back(ViolatorItem{
          .id = cands[i].id,
          .violation = cands[i].violation,
          .train = cands[i].train,
      });
    }
  }

  // Pareto front on (train.total, train.cold_access_ratio[0]).
  std::vector<CandidateB> pareto_cands;
  for (std::size_t i = 0; i < full.candidates.size(); ++i) {
    bool dominated = false;
    const double cost_i = full.candidates[i].train.total;
    const double cold_i = cold_ratio_zero(full.candidates[i]);
    for (std::size_t j = 0; j < full.candidates.size(); ++j) {
      if (i == j) {
        continue;
      }
      const double cost_j = full.candidates[j].train.total;
      const double cold_j = cold_ratio_zero(full.candidates[j]);
      if (cost_j <= cost_i && cold_j <= cold_i && (cost_j < cost_i || cold_j < cold_i)) {
        dominated = true;
        break;
      }
    }
    if (!dominated) {
      pareto_cands.push_back(full.candidates[i]);
    }
  }
  std::stable_sort(pareto_cands.begin(), pareto_cands.end(),
                   [](const CandidateB& a, const CandidateB& b) {
                     if (a.train.total != b.train.total) {
                       return a.train.total < b.train.total;
                     }
                     return a.id < b.id;
                   });
  std::vector<std::string> pareto_ids;
  pareto_ids.reserve(pareto_cands.size());
  for (const auto& c : pareto_cands) {
    pareto_ids.push_back(c.id);
  }

  // Stability {k, spearman}.
  const std::int64_t top_k_limit = (exp != nullptr && exp->top_k > 0) ? exp->top_k : 10;
  const std::int64_t k = std::min(top_k_limit, static_cast<std::int64_t>(full.candidates.size()));
  std::optional<double> spearman;
  if (k >= 2) {
    std::vector<CandidateB> by_train = full.candidates;
    std::stable_sort(by_train.begin(), by_train.end(),
                     [](const CandidateB& a, const CandidateB& b) {
                       if (a.train.total != b.train.total) {
                         return a.train.total < b.train.total;
                       }
                       return a.id < b.id;
                     });
    const std::span<const CandidateB> top_k_list(by_train.data(), static_cast<std::size_t>(k));
    const auto train_ranks =
        compute_ranks(top_k_list, [](const CandidateB& c) { return c.train.total; });
    const auto test_ranks =
        compute_ranks(top_k_list, [](const CandidateB& c) { return c.test.total; });
    spearman = compute_pearson(train_ranks, test_ranks);
  }

  std::optional<std::int64_t> train_ties_with_chosen;
  if (chosen_copy.has_value()) {
    std::int64_t ties = 0;
    for (const auto& c : full.candidates) {
      if (c.id != chosen_copy->id && c.train.total == chosen_copy->train.total) {
        ties++;
      }
    }
    train_ties_with_chosen = ties;
  }

  ProposalData prop_data{
      .schema = std::string(kSchemaProposalV2),
      .category = full.category,
      .status = std::move(status),
      .chosen_id = std::move(chosen_id),
      .chosen = std::move(chosen_copy),
      .baseline_id = std::move(baseline_id),
      .top_violators = std::move(top_violators),
      .pareto = std::move(pareto_ids),
      .stability = StabilityStats{.k = k, .spearman = spearman},
      .chosen_gap = chosen_gap,
      .train_ties_with_chosen = train_ties_with_chosen,
  };
  return ProposalResult{.data = std::move(prop_data), .policy = std::move(prop_pol)};
}

Result<void> write_proposal(const std::filesystem::path& out_dir, const ProposalData& prop_data,
                            const Policy* prop_policy) {
  const auto pol_path = out_dir / "proposed_policy.json";
  if (prop_data.status != "FEASIBLE") {
    const auto exists = report_detail::stat_optional(pol_path);
    if (!exists) {
      return fail(exists.error().kind,
                  std::format("stat proposed_policy.json: {}", exists.error().message),
                  exists.error().code);
    }
    if (*exists) {
      return fail(ErrorKind::kInvalid,
                  std::format("stale proposed_policy.json exists in {}", out_dir.string()));
    }
  }

  const auto prop_path = out_dir / "proposal.json";
  if (auto ok = write_artifact(prop_path, prop_data); !ok) {
    return fail(ok.error().kind, std::format("write proposal.json: {}", ok.error().message),
                ok.error().code);
  }

  if (prop_data.status == "FEASIBLE") {
    if (prop_policy == nullptr) {
      return fail(ErrorKind::kInvalid, "proposed policy is nil for FEASIBLE status");
    }
    const auto encoded = report_detail::encode_policy_json(*prop_policy);
    if (!encoded) {
      return fail(encoded.error().kind,
                  std::format("encode proposed_policy.json: {}", encoded.error().message),
                  encoded.error().code);
    }
    if (auto ok = artifact_detail::write_file_atomic(pol_path, *encoded); !ok) {
      return fail(ok.error().kind,
                  std::format("write proposed_policy.json: {}", ok.error().message),
                  ok.error().code);
    }
  }
  return {};
}

}  // namespace tiering::algo
