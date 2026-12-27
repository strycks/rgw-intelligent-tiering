// SPDX-License-Identifier: LGPL-2.1-or-later
#include "fast_sweep.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <future>
#include <latch>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "tiering/algo/aggregate.h"
#include "tiering/algo/artifact.h"
#include "tiering/algo/config.h"
#include "tiering/algo/cost.h"
#include "tiering/algo/fast.h"
#include "tiering/algo/fullsim.h"
#include "tiering/algo/trace.h"
#include "tiering/error.h"
#include "tiering/policy.h"

namespace tiering::algo::fast {
namespace {
Experiment experiment() {
  Experiment exp;
  exp.objective.minimize = "total_cost";
  exp.alpha_grid = {.3, .5};
  exp.k_per_alpha = 2;
  exp.top_k = 2;
  exp.theta_grid = {.1, 2, 1, 32, {}};
  exp.cd = {2, 3, 7};
  exp.workers = 1;
  exp.max_records = 100000;
  return exp;
}

TEST(Sweep, RejectsUnorderedOrRepeatedThresholds) {
  Policy policy;
  policy.tiers = {{"T0", {}, 1}, {"T1", {}, 0}};
  for (const auto& grid : {std::array{.1, .2, .2}, std::array{.1, .3, .2}}) {
    EXPECT_FALSE(sweep({}, {}, policy, 0, {0, 0, 1, 2}, grid, experiment()));
  }
}

std::map<int, Dataset> load_sparse_sweep_inputs() {
  std::ifstream in(TIERING_ALGO_FIXTURE_DIR "/sweep_sparse_inputs.txt");
  EXPECT_TRUE(in.is_open());
  std::map<int, Dataset> datasets;
  int current_tiers = 0;
  std::string line;
  while (std::getline(in, line)) {
    if (line.empty() || line[0] == '#') {
      continue;
    }
    std::istringstream ss(line);
    if (line[0] == 'T') {
      char tag = 0;
      EXPECT_TRUE(ss >> tag >> current_tiers);
      datasets[current_tiers];
      continue;
    }
    std::string id;
    EXPECT_TRUE(ss >> id);
    Object obj{id, std::stoi(id), {}, 0, 20, 4096, {}};
    std::string pair;
    while (ss >> pair) {
      const auto colon = pair.find(':');
      EXPECT_NE(colon, std::string::npos);
      obj.accesses.push_back({std::stoll(pair.substr(0, colon)),
                              static_cast<std::uint32_t>(std::stoul(pair.substr(colon + 1)))});
    }
    datasets[current_tiers].objects.push_back(std::move(obj));
  }
  return datasets;
}

TEST(Sweep, IgnoresBaseMinimumForEveryTierCount) {
  auto model = load_cost_model(TIERING_ALGO_FIXTURE_DIR "/fast_cost.json").value();
  auto exp = experiment();
  const auto datasets = load_sparse_sweep_inputs();
  // SHA-256 of the Go sweep JSON for the frozen two- and three-tier datasets. Four tiers uses
  // randomized coordinate-descent restarts, so it is checked by invariants below.
  const std::array golden{"ab2a0d071a1e0144fda27a2841acffadf61f9421c25332c2428bc7c5de466d1d",
                          "4737348a6ec51bf10c78afa47e63898deeb01e4d08b3892865a5771cbb302db8"};
  for (int n : {2, 3, 4}) {
    Policy policy;
    policy.ewma_alpha = .3;
    for (int i = 0; i < n; ++i) {
      policy.tiers.push_back({"T" + std::to_string(i), {}, .5 * (n - 1 - i)});
    }
    const Dataset& data = datasets.at(n);
    ASSERT_EQ(data.objects.size(), 25U);
    auto grid = build_theta_grid(exp.theta_grid, policy).value();
    std::string reference;
    for (int minimum : {0, 4096, 8192}) {
      policy.min_object_size_bytes = minimum;
      auto result = sweep(data, model, policy, 0, {0, 2, 11, 20}, grid, exp);
      ASSERT_TRUE(result) << result.error().message;
      result->schema = kSchemaSweepV3;
      result->category = {"test", 4096};
      auto valid = validate_artifact(*result);
      ASSERT_TRUE(valid) << valid.error().message;
      auto check = [](const CandidateA& c) {
        EXPECT_EQ(c.min_object_size_bytes, 0);
        EXPECT_TRUE(c.id.ends_with(";m=0"));
      };
      for (const auto& a : result->alphas) {
        check(a.best_unconstrained);
        EXPECT_EQ(a.counts.records_train, 225);
        EXPECT_EQ(a.counts.records_test, 225);
        EXPECT_EQ(a.cd.has_value(), n >= 4);
        EXPECT_EQ(a.theta_star_id, a.kept.front().id);
        for (const auto& c : a.kept) {
          check(c);
        }
      }
      for (const auto& c : result->top_k) {
        check(c);
      }
      auto candidates = build_candidate_list(policy, result->top_k);
      ASSERT_FALSE(candidates.empty());
      for (std::size_t i = 0; i < candidates.size(); ++i) {
        EXPECT_EQ(candidates[i].is_baseline, i == 0);
        EXPECT_EQ(candidates[i].min_object_size_bytes, i == 0 ? minimum : 0);
      }
      auto bytes = encode_artifact(*result).value();
      if (!minimum) {
        if (n <= 3) {
          EXPECT_EQ(bytes_sha256(bytes).value(), golden[static_cast<std::size_t>(n - 2)])
              << "tiers=" << n;
        } else {
          auto exp_two = exp;
          exp_two.workers = 2;
          auto two_workers = sweep(data, model, policy, 0, {0, 2, 11, 20}, grid, exp_two);
          ASSERT_TRUE(two_workers) << two_workers.error().message;
          two_workers->schema = kSchemaSweepV3;
          two_workers->category = {"test", 4096};
          EXPECT_EQ(encode_artifact(*two_workers).value(), bytes);
        }
        reference = bytes;
      }
      EXPECT_EQ(bytes, reference);
    }
  }
}

TEST(Sweep, OrdersAlphasAndProducesIdenticalBytesAcrossWorkers) {
  auto exp = experiment();
  exp.alpha_grid = {.1, .3, .5, .8};
  exp.refine_points = 1;
  exp.refine_rounds = 1;
  exp.refine_top = 1;
  Policy policy;
  policy.tiers = {{"T0", {}, 1}, {"T1", {}, .25}, {"T2", {}, 0}};
  auto model = load_cost_model(TIERING_ALGO_FIXTURE_DIR "/fast_cost.json").value();
  Dataset data;
  data.objects.push_back({"a", 0, {}, 0, 12, 4096, {{0, 1}, {3, 4}, {7, 6}}});
  auto grid = build_theta_grid(exp.theta_grid, policy).value();
  // Cancellation leaves a tiny nonzero move charge where exact replay has none.
  auto mismatch = sweep(data, model, policy, 1, {0, 0, 6, 12}, grid, exp);
  ASSERT_FALSE(mismatch);
  EXPECT_EQ(mismatch.error().message,
            "layer A table/evaluate mismatch: train move table=-0.000000000 eval=0.000000000 "
            "relErr=1.0000e+00");

  // Use binary-exact transition charges to isolate worker ordering from rounding.
  for (auto& transition : model.transitions) {
    transition.per_1000 = 1000;
  }
  model.init_derived();
  OPTData opt;
  opt.train.total = 2;
  std::string reference;
  for (int workers : {1, 2, 4, 8}) {
    exp.workers = workers;
    auto result = sweep(data, model, policy, 1, {0, 0, 6, 12}, grid, exp, &opt);
    ASSERT_TRUE(result) << result.error().message;
    EXPECT_EQ(result->initial_tier, "T1");
    ASSERT_GE(result->alphas.size(), 5U);
    double previous = 0;
    for (const auto& art : result->alphas) {
      EXPECT_GT(art.alpha, previous);
      previous = art.alpha;
      const auto& c = art.best_unconstrained;
      EXPECT_EQ(c.train.ratio_to_opt, c.train.total / 2);
      EXPECT_FALSE(c.test.ratio_to_opt);
    }
    auto bytes = encode_artifact(*result).value();
    if (workers == 1) {
      reference = bytes;
    }
    EXPECT_EQ(bytes, reference);
    std::reverse(exp.alpha_grid.begin(), exp.alpha_grid.end());
  }
}

TEST(Sweep, RefinesGeometricallyUsingNearestNeighborsInEachRound) {
  auto exp = experiment();
  exp.alpha_grid = {.7, .1, .3, .3, 0, 1};
  exp.refine_top = 1;
  exp.refine_points = 2;
  exp.refine_rounds = 2;
  Policy policy;
  policy.tiers = {{"T0", {}, 1}, {"T1", {}, 0}};
  auto result = sweep({}, {}, policy, 0, {0, 0, 1, 2}, std::array{.1, 1.}, exp).value();
  ASSERT_EQ(result.alphas.size(), 7U);
  // All train costs tie, so the leftmost alpha always wins.
  const std::array powers{0., 1. / 9, 2. / 9, 1. / 3, 2. / 3, 1.};
  const std::array rounds{0, 2, 2, 1, 1, 0, 0};
  for (std::size_t i = 0; i < result.alphas.size(); ++i) {
    const auto& art = result.alphas[i];
    EXPECT_EQ(art.round, rounds[i]);
    EXPECT_EQ(art.source, art.round ? "refine" : "coarse");
    EXPECT_NEAR(art.alpha, i == 6 ? .7 : .1 * std::pow(3., powers[i]), 1e-13);
  }
}

TEST(Sweep, RejectsNearDuplicateRefinementsButKeepsDistinctCoarseAlphas) {
  auto exp = experiment();
  exp.alpha_grid = {.5, .5000000004};
  exp.refine_top = 2;
  exp.refine_points = 2;
  exp.refine_rounds = 2;
  Policy policy;
  policy.tiers = {{"T0", {}, 1}, {"T1", {}, 0}};
  auto result = sweep({}, {}, policy, 0, {0, 0, 1, 2}, std::array{.1, 1.}, exp).value();
  EXPECT_EQ(result.alphas.size(), 2U);
}

TEST(Sweep, RefinesLeftOfTheWinningRightEndpoint) {
  auto exp = experiment();
  exp.alpha_grid = {.2, .8};
  exp.refine_top = 1;
  exp.refine_points = 1;
  exp.refine_rounds = 1;
  Policy policy;
  policy.tiers = {{"T0", {}, .5}, {"T1", {}, 0}};
  auto model = load_cost_model(TIERING_ALGO_FIXTURE_DIR "/fast_cost.json").value();
  Dataset data;
  data.objects.push_back({"a", 0, {}, 0, 3, 4096, {{0, 1}}});
  auto result = sweep(data, model, policy, 0, {0, 0, 2, 3}, std::array{.5}, exp).value();
  ASSERT_EQ(result.alphas.size(), 3U);
  EXPECT_EQ(result.top_k.front().alpha, .8);
  EXPECT_EQ(result.alphas[1].alpha, .4);
  EXPECT_EQ(result.alphas[1].round, 1);
}

TEST(Sweep, ComparesBothNeighborsAtTheRelativeTolerance) {
  auto exp = experiment();
  exp.refine_top = 1;
  exp.refine_points = 2;
  exp.refine_rounds = 1;
  Policy policy;
  policy.tiers = {{"T0", {}, 1}, {"T1", {}, 0}};
  auto count = [&](double gap) {
    exp.alpha_grid = {.5, .5 + gap};
    return sweep({}, {}, policy, 0, {0, 0, 1, 2}, std::array{.1, 1.}, exp).value().alphas.size();
  };
  // At the smaller spacing each third is close to only one of the endpoints.
  EXPECT_EQ(count(1.2e-9), 2U);
  EXPECT_EQ(count(3e-9), 4U);
}

TEST(Sweep, StopsOtherWorkersAndReportsEarliestFailureAfterJoining) {
  for (bool throw_first : {false, true}) {
    std::promise<void> later;
    auto exited = later.get_future();
    std::atomic<int> calls = 0;
    auto batch = detail::run_round(std::array{.1, .2, .3, .4}, 2,
                                   [&](double alpha) -> Result<AlphaArtifact> {
                                     ++calls;
                                     if (alpha == .2) {
                                       later.set_value_at_thread_exit();
                                       throw std::runtime_error("later");
                                     }
                                     if (alpha == .1) {
                                       exited.wait();
                                       if (throw_first) {
                                         throw std::runtime_error("first");
                                       }
                                     }
                                     return AlphaArtifact{};
                                   });
    ASSERT_FALSE(batch);
    EXPECT_EQ(calls.load(), 2);
    EXPECT_EQ(batch.error().message,
              throw_first ? "sweep worker (alpha=0.1): first" : "sweep worker (alpha=0.2): later");
  }
}

TEST(Sweep, ZeroWorkersStillExecutesJobs) {
  auto result = detail::run_round(std::array{.1}, 0, [](double) -> Result<AlphaArtifact> {
    return fail(ErrorKind::kInvalid, "ran");
  });
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error().message, "ran");
}

TEST(Sweep, ClampsCustomGridWithoutDroppingTheBaseRestart) {
  auto exp = experiment();
  exp.cd = {1, 1, 42};
  Policy policy;
  policy.tiers = {{"T0", {}, 10}, {"T1", {}, 5}, {"T2", {}, 1}, {"T3", {}, 0}};
  auto result = sweep({}, {}, policy, 0, {0, 0, 1, 2}, std::array{.1, .5, 1., 2.}, exp);
  ASSERT_TRUE(result);
  EXPECT_EQ(result->top_k.front().theta, (std::vector<double>{2, 2, .1}));
}

TEST(Sweep, ReturnsFirstAlphaErrorAndStopsClaimingJobs) {
  auto exp = experiment();
  exp.max_records = 5;
  exp.workers = 8;
  exp.alpha_grid = {.5, .3, .1};
  Policy policy;
  policy.tiers = {{"T0", {}, 1}, {"T1", {}, 0}};
  Dataset data;
  data.objects.push_back({"a", 0, {}, 0, 15, 4096, {}});
  auto result = sweep(data, {}, policy, 0, {0, 0, 8, 15}, std::array{.1, 1.}, exp);
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error().message,
            "build tables (alpha=0.1): max_records exceeded (alpha=0.1): count 28 > limit 5");
  std::atomic<int> calls = 0;
  auto failed = detail::run_round(exp.alpha_grid, 1, [&](double) -> Result<AlphaArtifact> {
    ++calls;
    return fail(ErrorKind::kInvalid, "failed");
  });
  EXPECT_FALSE(failed);
  EXPECT_EQ(calls.load(), 1);
}

TEST(Sweep, PublishesInAlphaOrderWhenFirstJobFinishesLast) {
  std::latch third(1);
  auto batch = detail::run_round(std::array{.1, .2, .3}, 2, [&](double a) -> Result<AlphaArtifact> {
    if (a == .1) {
      third.wait();
    }
    if (a == .3) {
      third.count_down();
    }
    AlphaArtifact out;
    out.alpha = a;
    return out;
  });
  ASSERT_TRUE(batch);
  ASSERT_EQ(batch->size(), 3U);
  EXPECT_EQ(batch->front().alpha, .1);
  EXPECT_EQ(batch->back().alpha, .3);
}

TEST(Sweep, ChecksRelativeErrorEvenForTinyCosts) {
  WindowMetrics table, exact;
  table.total = 1 + 5e-10;
  exact.total = 1;
  EXPECT_TRUE(detail::compare_metrics("train", table, exact));
  table.move = 1e-14;
  auto error = detail::compare_metrics("train", table, exact);
  ASSERT_FALSE(error);
  EXPECT_EQ(error.error().message,
            "layer A table/evaluate mismatch: train move table=0.000000000 eval=0.000000000 "
            "relErr=1.0000e+00");
  table.move = 0;
  table.cold_access_ratio = {0, .2};
  exact.cold_access_ratio = {0, .1};
  error = detail::compare_metrics("test", table, exact);
  ASSERT_FALSE(error);
  EXPECT_EQ(error.error().message,
            "layer A table/evaluate mismatch: test cold_ratio[1] table=0.200000000 "
            "eval=0.100000000 relErr=5.0000e-01");
}

TEST(Sweep, ChecksColdAccessAtEachRequestedTier) {
  WindowMetrics metrics;
  metrics.cold_access_ratio = {.8, 0};
  metrics.mean_latency_ms = 10;
  ResolvedConstraint glacier{"cold_access_ratio", "GLACIER", 2, .1};
  ResolvedConstraint cold{"cold_access_ratio", "COLD", 1, .5};
  EXPECT_TRUE(check_feasibility({"", {glacier}}, metrics).first);
  for (const auto& obj : std::vector<ResolvedObjective>{{"", {cold}}, {"", {glacier, cold}}}) {
    const auto [ok, violation] = check_feasibility(obj, metrics);
    EXPECT_FALSE(ok);
    EXPECT_GT(violation, 0);
  }
}

TEST(Sweep, PlateauFavorsSmallestThresholdsAndAlpha) {
  auto model = load_cost_model(TIERING_ALGO_EXAMPLE_DIR "/cost.aws-us-east-1.json").value();
  Dataset data;
  for (int i = 0; i < 5; ++i) {
    data.objects.push_back({std::to_string(i), i, "decay", 0, 10, 4096, {{0, 1}}});
  }
  Policy policy;
  policy.tiers = {{"STANDARD", {}, .05}, {"COLD", {}, .01}, {"GLACIER", {}, 0}};
  auto exp = experiment();
  exp.alpha_grid = {.01, .05};
  exp.k_per_alpha = 10;
  exp.top_k = 10;
  const std::array grid{.0001, .0005, .001, .005, .05};
  Windows windows{0, 0, 2, 10};
  auto result = sweep(data, model, policy, 0, windows, grid, exp).value();
  ASSERT_EQ(result.alphas.size(), 2U);
  EXPECT_EQ(result.alphas[0].kept.front().train.total, result.alphas[1].kept.front().train.total);
  for (const auto& art : result.alphas) {
    int ties = 0;
    std::vector<double> first;
    for (std::size_t i = 1; i < grid.size(); ++i) {
      for (std::size_t j = 0; j < i; ++j) {
        std::vector<double> theta{grid[i], grid[j]};
        auto exact = evaluate(data, model, result.tiers, 0, art.alpha, theta, 0, windows).value();
        EXPECT_GE(exact.train.total, art.kept.front().train.total);
        if (exact.train.total == art.kept.front().train.total && exact.train.move == 0) {
          if (ties++ == 0) {
            first = theta;
          }
        }
      }
    }
    EXPECT_GE(ties, 2);
    EXPECT_EQ(art.kept.front().theta, first);
    EXPECT_EQ(art.best_unconstrained.theta, first);
  }
  ASSERT_FALSE(result.top_k.empty());
  EXPECT_EQ(result.top_k.front().alpha, .01);
}
}  // namespace
}  // namespace tiering::algo::fast
