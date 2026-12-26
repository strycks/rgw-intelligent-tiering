// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/algo/fullsim.h"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <format>
#include <limits>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "object_prices.h"
#include "tiering/algo/aggregate.h"
#include "tiering/algo/artifact.h"
#include "tiering/algo/cost.h"
#include "tiering/error.h"
#include "tiering/policy.h"

namespace tiering::algo {
namespace {

Result<void> validate_dataset(const Dataset& ds) {
  if (ds.config.start_day < 0) {
    return fail(ErrorKind::kInvalid,
                std::format("dataset start_day must be >= 0, got {}", ds.config.start_day));
  }
  if (ds.config.n_days < 0) {
    return fail(ErrorKind::kInvalid,
                std::format("dataset n_days must be >= 0, got {}", ds.config.n_days));
  }
  if (ds.config.start_day > std::numeric_limits<std::int64_t>::max() - ds.config.n_days) {
    return fail(ErrorKind::kInvalid, "dataset day range overflows int64");
  }
  if (ds.objects.size() > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max())) {
    return fail(ErrorKind::kInvalid, "object count exceeds int32 index limit");
  }
  for (std::size_t i = 0; i < ds.objects.size(); ++i) {
    if (ds.objects[i].index != static_cast<std::int32_t>(i)) {
      return fail(ErrorKind::kInvalid,
                  std::format("object \"{}\" index {} does not match position {}", ds.objects[i].id,
                              ds.objects[i].index, i));
    }
  }
  return {};
}

struct AccWindow {
  double total = 0.0;
  double storage = 0.0;
  double access = 0.0;
  double move = 0.0;
  double eval = 0.0;
  std::int64_t eval_jobs = 0;
  std::uint64_t total_y = 0;  // Unsigned to match Go int64 wrapping without UB.
  double lat_sum = 0.0;
  std::vector<std::uint64_t> cold_y;
  std::vector<std::int64_t> trans;  // [from_t * n_tiers + to_t]

  explicit AccWindow(std::size_t n_tiers) : cold_y(n_tiers, 0), trans(n_tiers * n_tiers, 0) {}

  WindowMetrics finish(std::size_t n_tiers, std::span<const std::string> pair_names) const {
    std::vector<double> cold_ratio(n_tiers > 0 ? n_tiers - 1 : 0, 0.0);
    double mean_lat = 0.0;
    const auto total_y_signed = std::bit_cast<std::int64_t>(total_y);
    if (total_y_signed > 0) {
      const auto denom = static_cast<double>(total_y_signed);
      mean_lat = lat_sum / denom;
      for (std::size_t j = 1; j < n_tiers; ++j) {
        cold_ratio[j - 1] = static_cast<double>(std::bit_cast<std::int64_t>(cold_y[j])) / denom;
      }
    }
    std::map<std::string, std::int64_t> trans_map;
    for (std::size_t idx = 0; idx < trans.size(); ++idx) {
      if (trans[idx] != 0) {
        trans_map[pair_names[idx]] += trans[idx];
      }
    }
    return WindowMetrics{
        .total = total,
        .storage = storage,
        .access = access,
        .move = move,
        .eval = eval,
        .cold_access_ratio = std::move(cold_ratio),
        .mean_latency_ms = mean_lat,
        .transitions = std::move(trans_map),
        .eval_jobs = eval_jobs,
        .tier_fraction = std::nullopt,
        .ratio_to_opt = std::nullopt,
    };
  }
};

void close_residence_interval(std::int64_t start_day, std::int64_t end_day, int tier_idx,
                              const ObjectPrices& prices, std::int64_t train_start,
                              std::int64_t train_end, std::int64_t test_start,
                              std::int64_t test_end, AccWindow& train_metrics,
                              AccWindow& test_metrics, AccWindow& class_train,
                              AccWindow& class_test) {
  if (end_day <= start_day) {
    return;
  }
  const double st_rate = prices.storage[static_cast<std::size_t>(tier_idx)];

  const std::int64_t a_train = std::max(start_day, train_start);
  const std::int64_t b_train = std::min(end_day, train_end);
  if (b_train > a_train) {
    const double c = static_cast<double>(b_train - a_train) * st_rate;
    train_metrics.storage += c;
    train_metrics.total += c;
    class_train.storage += c;
    class_train.total += c;
  }

  const std::int64_t a_test = std::max(start_day, test_start);
  const std::int64_t b_test = std::min(end_day, test_end);
  if (b_test > a_test) {
    const double c = static_cast<double>(b_test - a_test) * st_rate;
    test_metrics.storage += c;
    test_metrics.total += c;
    class_test.storage += c;
    class_test.total += c;
  }
}

Result<int> resolve_initial_tier(const Policy& pol, const SimulationConfig& cfg) {
  const auto n_tiers = static_cast<int>(pol.tiers.size());
  int initial_tier = cfg.initial_tier;
  if (initial_tier < 0 || initial_tier >= n_tiers) {
    if (!cfg.initial_storage_class.empty()) {
      const int idx = tier_of(pol, cfg.initial_storage_class);
      if (idx >= 0) {
        return idx;
      }
      return fail(ErrorKind::kInvalid,
                  std::format("initial storage class \"{}\" not found in policy",
                              cfg.initial_storage_class));
    }
    return fail(ErrorKind::kInvalid,
                std::format("initial tier {} out of bounds [0, {})", initial_tier, n_tiers));
  }
  if (!cfg.initial_storage_class.empty() && initial_tier == 0) {
    const int idx = tier_of(pol, cfg.initial_storage_class);
    if (idx > 0) {
      initial_tier = idx;
    }
  }
  return initial_tier;
}

void record_access_window(AccWindow& win, double ac_cost, std::uint32_t count, double lat,
                          int tier_idx, std::size_t n_tiers) {
  const auto cnt = static_cast<std::uint64_t>(count);
  win.access += ac_cost;
  win.total += ac_cost;
  win.total_y += cnt;
  win.lat_sum += lat;
  for (std::size_t j = 1; j < n_tiers; ++j) {
    if (tier_idx >= static_cast<int>(j)) {
      win.cold_y[j] += cnt;
    }
  }
}

}  // namespace

std::map<std::string, std::int64_t> JobPathCounts::to_map() const {
  return {
      {"recalc", recalc},
      {"transition", transition},
      {"k0", k0},
      {"too_small", too_small},
  };
}

Result<PreprocessedDataset> preprocess(const Dataset& ds) {
  if (auto ok = validate_dataset(ds); !ok) {
    return fail(ok.error().kind, ok.error().message, ok.error().code);
  }

  const std::int64_t start_day = ds.config.start_day;
  const std::int64_t n_days = ds.config.n_days;
  const std::int64_t end_day = start_day + n_days;

  PreprocessedDataset pre;
  pre.start_day_ = start_day;
  pre.n_days_ = n_days;
  pre.n_objects_ = ds.objects.size();
  pre.day_offsets_.assign(static_cast<std::size_t>(n_days) + 1, 0);

  std::size_t total_in_window = 0;
  for (const auto& obj : ds.objects) {
    for (const auto& acc : obj.accesses) {
      if (acc.day >= start_day && acc.day < end_day) {
        const auto day_idx = static_cast<std::size_t>(acc.day - start_day);
        ++pre.day_offsets_[day_idx + 1];
        ++total_in_window;
      }
    }
  }

  if (total_in_window == 0) {
    return pre;
  }

  for (std::size_t d = 0; d < static_cast<std::size_t>(n_days); ++d) {
    pre.day_offsets_[d + 1] += pre.day_offsets_[d];
  }

  pre.items_.resize(total_in_window);
  std::vector<std::size_t> cursor(pre.day_offsets_.begin(), pre.day_offsets_.end() - 1);
  for (std::size_t i = 0; i < ds.objects.size(); ++i) {
    const auto idx = static_cast<std::int32_t>(i);
    for (const auto& acc : ds.objects[i].accesses) {
      if (acc.day >= start_day && acc.day < end_day) {
        const auto day_idx = static_cast<std::size_t>(acc.day - start_day);
        pre.items_[cursor[day_idx]++] = DayAccessItem{
            .obj_idx = idx,
            .count = acc.count,
        };
      }
    }
  }

  return pre;
}

Result<RunCandidateOutput> run_candidate(const Dataset& ds, const PreprocessedDataset* pre,
                                         const SimulationConfig& cfg, const Candidate& cand) {
  if (cfg.cost_model == nullptr) {
    return fail(ErrorKind::kInvalid, "cost_model must not be null");
  }
  if (auto ok = validate_dataset(ds); !ok) {
    return fail(ok.error().kind, ok.error().message, ok.error().code);
  }
  if (cfg.warmup_days < 0 ||
      ds.config.start_day > std::numeric_limits<std::int64_t>::max() - cfg.warmup_days) {
    return fail(
        ErrorKind::kInvalid,
        std::format("warmup_days {} is negative or overflows train_start", cfg.warmup_days));
  }
  if (pre != nullptr && !pre->matches(ds)) {
    return fail(ErrorKind::kInvalid,
                "preprocessed dataset does not match dataset object count or day range");
  }

  const auto pol_res = build_policy(cfg.base_policy, cand);
  if (!pol_res) {
    return fail(pol_res.error().kind, pol_res.error().message, pol_res.error().code);
  }
  const Policy& pol = *pol_res;

  const auto init_res = resolve_initial_tier(pol, cfg);
  if (!init_res) {
    return fail(init_res.error().kind, init_res.error().message, init_res.error().code);
  }
  const int initial_tier = *init_res;

  const std::size_t n_tiers = pol.tiers.size();
  std::vector<std::string> tier_names(n_tiers);
  std::vector<double> latency_ms(n_tiers, 0.0);
  for (std::size_t t = 0; t < n_tiers; ++t) {
    tier_names[t] = pol.tiers[t].storage_class;
    const auto it = cfg.cost_model->tiers.find(tier_names[t]);
    if (it != cfg.cost_model->tiers.end()) {
      latency_ms[t] = static_cast<double>(it->second.latency_ms);
    }
  }

  std::vector<std::string> pair_names(n_tiers * n_tiers);
  for (std::size_t from_t = 0; from_t < n_tiers; ++from_t) {
    for (std::size_t to_t = 0; to_t < n_tiers; ++to_t) {
      if (from_t != to_t) {
        pair_names[from_t * n_tiers + to_t] = tier_names[from_t] + "->" + tier_names[to_t];
      }
    }
  }

  const std::size_t num_objects = ds.objects.size();
  std::vector<SimState> states(num_objects);
  std::vector<std::uint8_t> has_state(num_objects, 0);
  std::vector<int> cur_tier(num_objects, initial_tier);
  std::vector<std::int64_t> res_start(num_objects, 0);
  std::vector<std::uint64_t> cumulative_cnt(num_objects, 0);
  std::vector<std::uint8_t> has_hint_day(num_objects, 0);
  std::vector<std::int64_t> last_hint_day(num_objects, 0);

  // Deduplicate ObjectPrices by size_bytes so uniform-size traces build one table.
  std::vector<ObjectPrices> price_table;
  std::unordered_map<std::int64_t, std::size_t> price_idx_by_size;
  std::vector<std::size_t> obj_price_idx(num_objects, 0);

  std::vector<std::string> class_names;
  std::unordered_map<std::string, std::size_t> class_idx_by_name;
  std::vector<std::size_t> obj_class_idx(num_objects, 0);

  for (std::size_t i = 0; i < num_objects; ++i) {
    const Object& obj = ds.objects[i];
    res_start[i] = obj.create_day;

    auto [pit, pinserted] = price_idx_by_size.try_emplace(obj.size, price_table.size());
    if (pinserted) {
      price_table.push_back(build_object_prices(*cfg.cost_model, tier_names, obj.size));
    }
    obj_price_idx[i] = pit->second;

    std::string cls = obj.label_class;
    if (cls.empty() && !cfg.labels.empty()) {
      if (const auto lit = cfg.labels.find(obj.id); lit != cfg.labels.end()) {
        cls = lit->second;
      }
    }
    if (cls.empty()) {
      cls = "unlabeled";
    }
    auto [cit, cinserted] = class_idx_by_name.try_emplace(cls, class_names.size());
    if (cinserted) {
      class_names.push_back(std::move(cls));
    }
    obj_class_idx[i] = cit->second;
  }

  const std::size_t num_classes = class_names.size();
  std::vector<AccWindow> class_train(num_classes, AccWindow(n_tiers));
  std::vector<AccWindow> class_test(num_classes, AccWindow(n_tiers));
  AccWindow train_metrics(n_tiers);
  AccWindow test_metrics(n_tiers);
  std::vector<std::int64_t> total_trans(n_tiers * n_tiers, 0);
  JobPathCounts jobs_by_path;

  std::optional<DetailedHistory> history;
  if (cfg.record_details) {
    history.emplace();
  }

  PreprocessedDataset local_pre;
  if (pre == nullptr) {
    auto pre_res = preprocess(ds);
    if (!pre_res) {
      return fail(pre_res.error().kind, pre_res.error().message, pre_res.error().code);
    }
    local_pre = std::move(*pre_res);
    pre = &local_pre;
  }

  const std::int64_t start_day = ds.config.start_day;
  const std::int64_t end_day = start_day + ds.config.n_days;
  const std::int64_t train_start = start_day + cfg.warmup_days;
  const std::int64_t train_end = cfg.split_day;
  const std::int64_t test_start = cfg.split_day;
  const std::int64_t test_end = end_day;
  const auto eval_cost_per_job = static_cast<double>(cfg.cost_model->evaluation.per_job);

  // Entries at day d fire at d + 1 or later, so nothing past end_day - 2 can ever become due.
  const std::optional<std::int64_t> max_sched_day =
      start_day < end_day ? std::optional<std::int64_t>{end_day - 2} : std::nullopt;
  SimSchedule schedule(max_sched_day);
  std::vector<std::int32_t> due;

  for (std::int64_t today = start_day; today < end_day; ++today) {
    const bool in_train = today >= train_start && today < train_end;
    const bool in_test = today >= test_start && today < test_end;

    // 1. Drain all due entries (day < today), sorted by object index and deduplicated.
    schedule.pop_due(today, due);

    // 2. Evaluate each due object before today's accesses.
    for (const std::int32_t obj_idx : due) {
      const auto idx = static_cast<std::size_t>(obj_idx);
      const Object& obj = ds.objects[idx];
      if (today >= obj.end_day) {
        continue;
      }

      SimState* st = has_state[idx] != 0 ? &states[idx] : nullptr;
      const int prev_tier = cur_tier[idx];
      const auto tot_events = std::bit_cast<std::int64_t>(cumulative_cnt[idx]);
      const auto res =
          evaluate_job(today, obj.id, st, tier_names[static_cast<std::size_t>(prev_tier)], obj.size,
                       tot_events, pol, *cfg.cost_model, schedule, obj_idx);
      if (!res) {
        return fail(res.error().kind, res.error().message, res.error().code);
      }

      if (has_state[idx] == 0 && res->outcome != JobOutcome::kNoData) {
        has_state[idx] = 1;
        states[idx] = SimState{
            .last_eval_day = today,
            .last_cnt = tot_events,
            .score = res->score,
        };
      }

      switch (res->outcome) {
        case JobOutcome::kRecalc:
          ++jobs_by_path.recalc;
          break;
        case JobOutcome::kTransition:
          ++jobs_by_path.transition;
          break;
        case JobOutcome::kK0:
          ++jobs_by_path.k0;
          break;
        case JobOutcome::kTooSmall:
          ++jobs_by_path.too_small;
          break;
        case JobOutcome::kNoData:
          break;
      }

      if (history.has_value() && res->outcome != JobOutcome::kNoData) {
        history->job_days[obj_idx].push_back(today);
        history->score_by_day[obj_idx][today] = res->score;
        history->k_by_day[obj_idx][today] = res->k;
        history->next_day_by_day[obj_idx][today] = res->next_eval_day;
      }

      const std::size_t cls_idx = obj_class_idx[idx];

      if (res->outcome == JobOutcome::kTransition) {
        close_residence_interval(res_start[idx], today, prev_tier, price_table[obj_price_idx[idx]],
                                 train_start, train_end, test_start, test_end, train_metrics,
                                 test_metrics, class_train[cls_idx], class_test[cls_idx]);
        res_start[idx] = today;
        cur_tier[idx] = res->new_tier_idx;

        const std::size_t pair_idx = static_cast<std::size_t>(prev_tier) * n_tiers +
                                     static_cast<std::size_t>(res->new_tier_idx);
        ++total_trans[pair_idx];
        if (in_train) {
          train_metrics.move += res->move_cost;
          train_metrics.total += res->move_cost;
          ++train_metrics.trans[pair_idx];
          class_train[cls_idx].move += res->move_cost;
          class_train[cls_idx].total += res->move_cost;
          ++class_train[cls_idx].trans[pair_idx];
        }
        if (in_test) {
          test_metrics.move += res->move_cost;
          test_metrics.total += res->move_cost;
          ++test_metrics.trans[pair_idx];
          class_test[cls_idx].move += res->move_cost;
          class_test[cls_idx].total += res->move_cost;
          ++class_test[cls_idx].trans[pair_idx];
        }
      }

      if (res->outcome != JobOutcome::kNoData) {
        if (in_train) {
          ++train_metrics.eval_jobs;
          train_metrics.eval += eval_cost_per_job;
          train_metrics.total += eval_cost_per_job;
          ++class_train[cls_idx].eval_jobs;
          class_train[cls_idx].eval += eval_cost_per_job;
          class_train[cls_idx].total += eval_cost_per_job;
        }
        if (in_test) {
          ++test_metrics.eval_jobs;
          test_metrics.eval += eval_cost_per_job;
          test_metrics.total += eval_cost_per_job;
          ++class_test[cls_idx].eval_jobs;
          class_test[cls_idx].eval += eval_cost_per_job;
          class_test[cls_idx].total += eval_cost_per_job;
        }
      }
    }

    // 3. Record post-transition tiers for today when history is enabled.
    if (history.has_value()) {
      for (std::size_t i = 0; i < num_objects; ++i) {
        history->tier_by_day[static_cast<std::int32_t>(i)][today] =
            tier_names[static_cast<std::size_t>(cur_tier[i])];
      }
    }

    // 4. Process today's accesses in dataset order and insert a schedule hint for today.
    for (const DayAccessItem& item : pre->accesses_on(today)) {
      const auto idx = static_cast<std::size_t>(item.obj_idx);
      const Object& obj = ds.objects[idx];
      if (today >= obj.create_day && today < obj.end_day) {
        cumulative_cnt[idx] += static_cast<std::uint64_t>(item.count);

        const int t_idx = cur_tier[idx];
        const double ac_cost = price_table[obj_price_idx[idx]].access_cost(
            static_cast<std::size_t>(t_idx), item.count);
        const double lat =
            static_cast<double>(item.count) * latency_ms[static_cast<std::size_t>(t_idx)];
        const std::size_t cls_idx = obj_class_idx[idx];

        if (in_train) {
          record_access_window(train_metrics, ac_cost, item.count, lat, t_idx, n_tiers);
          record_access_window(class_train[cls_idx], ac_cost, item.count, lat, t_idx, n_tiers);
        }
        if (in_test) {
          record_access_window(test_metrics, ac_cost, item.count, lat, t_idx, n_tiers);
          record_access_window(class_test[cls_idx], ac_cost, item.count, lat, t_idx, n_tiers);
        }

        if (has_hint_day[idx] == 0 || last_hint_day[idx] != today) {
          has_hint_day[idx] = 1;
          last_hint_day[idx] = today;
          schedule.insert(today, item.obj_idx);
        }
      }
    }
  }

  // Close remaining residence intervals up to min(obj.end_day, end_day).
  for (std::size_t i = 0; i < num_objects; ++i) {
    const Object& obj = ds.objects[i];
    const std::int64_t end = std::min(obj.end_day, end_day);
    if (end > res_start[i]) {
      const std::size_t cls_idx = obj_class_idx[i];
      close_residence_interval(res_start[i], end, cur_tier[i], price_table[obj_price_idx[i]],
                               train_start, train_end, test_start, test_end, train_metrics,
                               test_metrics, class_train[cls_idx], class_test[cls_idx]);
    }
  }

  std::vector<double> final_fraction(n_tiers, 0.0);
  std::int64_t living_count = 0;
  std::vector<std::int64_t> tier_counts(n_tiers, 0);
  for (std::size_t i = 0; i < num_objects; ++i) {
    if (ds.objects[i].end_day >= end_day) {
      ++living_count;
      const int t_idx = cur_tier[i];
      if (t_idx >= 0 && static_cast<std::size_t>(t_idx) < n_tiers) {
        ++tier_counts[static_cast<std::size_t>(t_idx)];
      }
    }
  }
  if (living_count > 0) {
    const auto denom = static_cast<double>(living_count);
    for (std::size_t t = 0; t < n_tiers; ++t) {
      final_fraction[t] = static_cast<double>(tier_counts[t]) / denom;
    }
  }

  std::map<std::string, std::int64_t> total_trans_map;
  for (std::size_t idx = 0; idx < total_trans.size(); ++idx) {
    if (total_trans[idx] != 0) {
      total_trans_map[pair_names[idx]] += total_trans[idx];
    }
  }

  std::map<std::string, ClassWindowMetrics> by_class;
  for (std::size_t c = 0; c < num_classes; ++c) {
    by_class.emplace(class_names[c], ClassWindowMetrics{
                                         .train = class_train[c].finish(n_tiers, pair_names),
                                         .test = class_test[c].finish(n_tiers, pair_names),
                                     });
  }

  return RunCandidateOutput{
      .result =
          CandidateResult{
              .candidate = cand,
              .train = train_metrics.finish(n_tiers, pair_names),
              .test = test_metrics.finish(n_tiers, pair_names),
              .jobs_by_path = jobs_by_path,
              .transitions = std::move(total_trans_map),
              .final_tier_fraction = std::move(final_fraction),
              .by_class = std::move(by_class),
          },
      .history = std::move(history),
  };
}

Result<FullSimulationOutput> run_full_simulation(const Dataset& ds, const SimulationConfig& cfg,
                                                 std::span<const Candidate> candidates) {
  const auto pre_res = preprocess(ds);
  if (!pre_res) {
    return fail(pre_res.error().kind, pre_res.error().message, pre_res.error().code);
  }
  const PreprocessedDataset& pre = *pre_res;
  std::vector<CandidateResult> results;
  results.reserve(candidates.size());

  for (const Candidate& cand : candidates) {
    auto out = run_candidate(ds, &pre, cfg, cand);
    if (!out) {
      return fail(
          out.error().kind,
          std::format("failed candidate (alpha={:.4f}): {}", cand.alpha, out.error().message),
          out.error().code);
    }
    results.push_back(std::move(out->result));
  }

  return FullSimulationOutput{
      .schema = std::string(kSchemaFullSimV1),
      .candidates = std::move(results),
  };
}

}  // namespace tiering::algo
