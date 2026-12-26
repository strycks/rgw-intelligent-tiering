// SPDX-License-Identifier: LGPL-2.1-or-later
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <format>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "tiering/algo/artifact.h"
#include "tiering/algo/cost.h"
#include "tiering/algo/fullsim.h"
#include "tiering/error.h"
#include "tiering/ewma.h"
#include "tiering/policy.h"
#include "tiering/transition.h"

namespace tiering::algo {

std::string_view job_outcome_name(JobOutcome outcome) noexcept {
  switch (outcome) {
    case JobOutcome::kRecalc:
      return "recalc";
    case JobOutcome::kTransition:
      return "transition";
    case JobOutcome::kK0:
      return "k0";
    case JobOutcome::kTooSmall:
      return "too_small";
    case JobOutcome::kNoData:
      return "no_data";
  }
  return "unknown";
}

void SimSchedule::insert(std::int64_t day, std::int32_t obj_idx) {
  if (day < 0) {
    return;
  }
  if (max_scheduled_day_.has_value() && day > *max_scheduled_day_) {
    return;
  }
  buckets_[day].push_back(obj_idx);
}

void SimSchedule::pop_due(std::int64_t today, std::vector<std::int32_t>& out) {
  out.clear();
  auto it = buckets_.begin();
  while (it != buckets_.end() && it->first < today) {
    const auto& objs = it->second;
    out.insert(out.end(), objs.begin(), objs.end());
    it = buckets_.erase(it);
  }
  if (out.size() > 1) {
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
  }
}

bool SimSchedule::contains(std::int64_t day, std::int32_t obj_idx) const {
  const auto it = buckets_.find(day);
  if (it == buckets_.end()) {
    return false;
  }
  return std::find(it->second.begin(), it->second.end(), obj_idx) != it->second.end();
}

Result<Policy> build_policy(const Policy& base, const Candidate& cand) {
  Policy p = base;
  p.ewma_alpha = cand.alpha;
  p.min_object_size_bytes = cand.min_object_size_bytes;
  if (cand.defer_days > 0) {
    p.defer_days = cand.defer_days;
  }
  if (cand.max_eval_horizon_days > 0) {
    p.max_eval_horizon_days = cand.max_eval_horizon_days;
  }

  const std::size_t n_tiers = p.tiers.size();
  if (n_tiers > 0 && cand.theta.size() == n_tiers - 1) {
    for (std::size_t i = 0; i + 1 < n_tiers; ++i) {
      p.tiers[i].min_score = cand.theta[i];
    }
    p.tiers[n_tiers - 1].min_score = 0.0;
  } else if (cand.theta.size() == n_tiers) {
    for (std::size_t i = 0; i < n_tiers; ++i) {
      p.tiers[i].min_score = cand.theta[i];
    }
  } else {
    return fail(ErrorKind::kInvalid, std::format("cand theta length ({}) mismatch tier count ({})",
                                                 cand.theta.size(), n_tiers));
  }

  if (auto ok = validate_policy(p); !ok) {
    return fail(ErrorKind::kInvalid,
                std::format("candidate policy invalid: {}", ok.error().message), ok.error().code);
  }
  return p;
}

Result<JobResult> evaluate_job(std::int64_t today, std::string_view obj_id, SimState* st,
                               std::string_view cur_tier, std::int64_t cur_size,
                               std::int64_t tot_events, const Policy& pol, const CostModel& cm,
                               SimSchedule& schedule, std::int32_t obj_idx) {
  // Second evaluation on the same day leaves durable state unchanged and re-hints if new events
  // arrived after the earlier evaluation.
  if (st != nullptr && st->last_eval_day == today) {
    if (tot_events > st->last_cnt) {
      schedule.insert(today, obj_idx);
    }
    return JobResult{
        .outcome = JobOutcome::kK0,
        .new_tier = std::string(cur_tier),
        .new_tier_idx = tier_of(pol, cur_tier),
        .move_pair = {},
        .move_cost = 0.0,
        .next_eval_day = -1,
        .evaluated_day = today,
        .k = 0,
        .score = st->score,
    };
  }

  if (st == nullptr && tot_events == 0) {
    return JobResult{
        .outcome = JobOutcome::kNoData,
        .new_tier = std::string(cur_tier),
        .new_tier_idx = tier_of(pol, cur_tier),
        .move_pair = {},
        .move_cost = 0.0,
        .next_eval_day = -1,
        .evaluated_day = today,
        .k = 0,
        .score = 0.0,
    };
  }

  std::int64_t k = 1;
  double base = 0.0;
  std::int64_t last_cnt = 0;
  if (st != nullptr) {
    if (today > st->last_eval_day) {
      const std::uint64_t day_diff =
          static_cast<std::uint64_t>(today) - static_cast<std::uint64_t>(st->last_eval_day);
      if (day_diff > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return fail(ErrorKind::kInvalid, "evaluation day delta overflows int64");
      }
      k = static_cast<std::int64_t>(day_diff);
    }
    base = st->score;
    last_cnt = st->last_cnt;
  }

  std::int64_t delta = 0;
  if (tot_events > last_cnt) {
    const std::uint64_t cnt_diff =
        static_cast<std::uint64_t>(tot_events) - static_cast<std::uint64_t>(last_cnt);
    if (cnt_diff > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
      return fail(ErrorKind::kInvalid, "event counter delta overflows int64");
    }
    delta = static_cast<std::int64_t>(cnt_diff);
  }

  const auto score = ewma_update(base, delta, k, pol.ewma_alpha);
  if (!score) {
    return fail(score.error().kind, std::format("ewma update error: {}", score.error().message),
                score.error().code);
  }

  const ObjectSnapshot snap{
      .mtime_ns = 0,
      .olh_epoch = 0,
      .size = static_cast<std::uint64_t>(cur_size),
      .storage_class = std::string(cur_tier),
      .has_id_tag = true,
      .is_current = true,
  };

  const auto dec = decide(pol, *score, snap, obj_id, today);
  if (!dec) {
    return fail(dec.error().kind, std::format("policy decide error: {}", dec.error().message),
                dec.error().code);
  }

  JobOutcome outcome = JobOutcome::kRecalc;
  std::string new_tier(cur_tier);
  int new_tier_idx = dec->cur_tier;
  std::string move_pair;
  double move_cost = 0.0;
  std::int64_t next = -1;

  if (dec->action == ActionType::kTransition) {
    outcome = JobOutcome::kTransition;
    new_tier = dec->target;
    new_tier_idx = dec->want_tier;
    move_pair = std::string(cur_tier) + "->" + new_tier;
    move_cost = cm.move_cost(cur_size, cur_tier, new_tier);

    const auto next_opt = next_eval_day(pol, *score, dec->want_tier, today);
    if (!next_opt) {
      return fail(next_opt.error().kind,
                  std::format("next eval day error: {}", next_opt.error().message),
                  next_opt.error().code);
    }
    next = next_opt->value_or(-1);
  } else {
    next = dec->next_eval_day.value_or(-1);
    if (dec->blocked_reason == "too_small") {
      outcome = JobOutcome::kTooSmall;
    } else {
      outcome = JobOutcome::kRecalc;
    }
  }

  if (st != nullptr) {
    st->last_eval_day = today;
    st->last_cnt = tot_events;
    st->score = *score;
  }

  if (next >= 0) {
    schedule.insert(next, obj_idx);
  }

  return JobResult{
      .outcome = outcome,
      .new_tier = std::move(new_tier),
      .new_tier_idx = new_tier_idx,
      .move_pair = std::move(move_pair),
      .move_cost = move_cost,
      .next_eval_day = next,
      .evaluated_day = today,
      .k = k,
      .score = *score,
  };
}

std::vector<Candidate> build_candidate_list(const Policy& base, std::span<const CandidateA> top_k) {
  const std::size_t num_tiers = base.tiers.size();
  const std::size_t theta_len = num_tiers > 0 ? num_tiers - 1 : 0;
  std::vector<double> base_thetas(theta_len, 0.0);
  for (std::size_t j = 0; j < theta_len; ++j) {
    base_thetas[j] = base.tiers[j].min_score;
  }

  std::string base_id =
      format_candidate_id(base.ewma_alpha, base_thetas, base.min_object_size_bytes);
  std::vector<Candidate> res;
  res.reserve(1 + top_k.size());
  res.push_back(Candidate{
      .id = base_id,
      .alpha = base.ewma_alpha,
      .theta = std::move(base_thetas),
      .min_object_size_bytes = base.min_object_size_bytes,
      .defer_days = base.defer_days,
      .max_eval_horizon_days = base.max_eval_horizon_days,
      .is_baseline = true,
  });

  std::unordered_set<std::string> seen;
  seen.reserve(1 + top_k.size());
  seen.insert(std::move(base_id));

  for (const CandidateA& cand : top_k) {
    std::string id = format_candidate_id(cand.alpha, cand.theta, 0);
    if (!seen.insert(id).second) {
      continue;
    }
    res.push_back(Candidate{
        .id = std::move(id),
        .alpha = cand.alpha,
        .theta = cand.theta,
        .min_object_size_bytes = 0,
        .defer_days = base.defer_days,
        .max_eval_horizon_days = base.max_eval_horizon_days,
        .is_baseline = false,
    });
  }
  return res;
}

}  // namespace tiering::algo
