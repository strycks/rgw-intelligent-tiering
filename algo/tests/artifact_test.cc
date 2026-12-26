// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/algo/artifact.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <sys/types.h>
#include <unistd.h>

#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <ios>
#include <limits>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "artifact_codec.h"
#include "artifact_test_helpers.h"
#include "temp_dir.h"
#include "tiering/error.h"
#include "tiering/file_io.h"

namespace tiering::algo {
namespace {

using artifact_test::check_generated_field_mutations;
using artifact_test::check_golden_round_trip;
using artifact_test::fixture_path;
using artifact_test::read_fixture;
using ::testing::HasSubstr;

TEST(Artifact, FormatCandidateIDMatchesGoGoldenVectors) {
  std::ifstream in(fixture_path("candidate_ids_golden.txt"));
  ASSERT_TRUE(in.is_open());
  std::size_t count = 0;
  std::string line;
  while (std::getline(in, line)) {
    if (line.empty() || line[0] == '#') {
      continue;
    }
    std::istringstream ss(line);
    std::uint64_t alpha_bits = 0;
    std::size_t theta_count = 0;
    ASSERT_TRUE(ss >> std::hex >> alpha_bits >> std::dec >> theta_count) << line;
    std::vector<double> theta;
    theta.reserve(theta_count);
    for (std::size_t i = 0; i < theta_count; ++i) {
      std::uint64_t th_bits = 0;
      ASSERT_TRUE(ss >> std::hex >> th_bits) << line;
      theta.push_back(std::bit_cast<double>(th_bits));
    }
    std::int64_t m = 0;
    std::string expected;
    ASSERT_TRUE(ss >> std::dec >> m >> expected) << line;
    EXPECT_EQ(format_candidate_id(std::bit_cast<double>(alpha_bits), theta, m), expected) << line;
    ++count;
  }
  EXPECT_GT(count, 300U);
}

TEST(Artifact, OptAndRecencyRoundTripGoGoldenFilesByteForByte) {
  for (const std::string_view name :
       {"artifact_opt_full.json", "artifact_opt_minimal.json", "artifact_opt_extreme.json"}) {
    check_golden_round_trip<OPTData>(name, kSchemaOptV3);
  }
  for (const std::string_view name : {"artifact_recency_full.json", "artifact_recency_minimal.json",
                                      "artifact_recency_extreme.json"}) {
    check_golden_round_trip<RecencyData>(name, kSchemaRecencyV1);
  }
}

TEST(Artifact, OptAndRecencyGeneratedFieldMutationsMatchSchema) {
  check_generated_field_mutations<OPTData>("artifact_opt_full.json", kSchemaOptV3, {});
  const std::set<std::string, std::less<>> recency_nullable = {
      "train.transitions",
      "train.tier_fraction",
      "train.ratio_to_opt",
      "test.transitions",
      "test.tier_fraction",
      "test.ratio_to_opt",
      "by_class[decay].train.transitions",
      "by_class[decay].train.tier_fraction",
      "by_class[decay].train.ratio_to_opt",
      "by_class[decay].test.transitions",
      "by_class[decay].test.tier_fraction",
      "by_class[decay].test.ratio_to_opt",
  };
  const std::set<std::string, std::less<>> recency_maps = {
      "transitions",
      "train.transitions",
      "test.transitions",
      "by_class",
      "by_class.decay.train.transitions",
      "by_class.decay.test.transitions",
  };
  check_generated_field_mutations<RecencyData>("artifact_recency_full.json", kSchemaRecencyV1,
                                               recency_nullable, recency_maps);
}

TEST(Artifact, RejectsEmptyTrailingDuplicateAndNonObjectDocuments) {
  EXPECT_FALSE(parse_artifact<OPTData>("", kSchemaOptV3).has_value());
  EXPECT_FALSE(parse_artifact<OPTData>("[]", kSchemaOptV3).has_value());
  EXPECT_FALSE(parse_artifact<OPTData>("null", kSchemaOptV3).has_value());
  const std::string valid = read_fixture("artifact_opt_full.json");
  EXPECT_FALSE(parse_artifact<OPTData>(valid + " {}", kSchemaOptV3).has_value());
  EXPECT_FALSE(parse_artifact<OPTData>(valid + " trailing", kSchemaOptV3).has_value());
}

TEST(Artifact, ValidatesOptConstraintsAndAllowsZeroTotals) {
  auto base = parse_artifact<OPTData>(read_fixture("artifact_opt_full.json"), kSchemaOptV3);
  ASSERT_TRUE(base.has_value());

  {
    OPTData zero = *base;
    zero.train = {};
    zero.test = {};
    zero.full = {};
    EXPECT_TRUE(validate_artifact(zero).has_value());
  }
  {
    OPTData bad = *base;
    bad.schema = "rgw-tiering-algo/opt/v2";
    const auto res = validate_artifact(bad);
    ASSERT_FALSE(res.has_value());
    EXPECT_THAT(res.error().message, HasSubstr("schema mismatch"));
  }
  {
    OPTData bad = *base;
    bad.category.size_bytes = 0;
    EXPECT_THAT(validate_artifact(bad).error().message, HasSubstr("category.size_bytes"));
  }
  {
    OPTData bad = *base;
    bad.category.name.clear();
    EXPECT_THAT(validate_artifact(bad).error().message, HasSubstr("category.name"));
  }
  {
    OPTData bad = *base;
    bad.tiers = {"STANDARD"};
    EXPECT_THAT(validate_artifact(bad).error().message, HasSubstr("tiers"));
  }
  {
    OPTData bad = *base;
    bad.tiers[1].clear();
    EXPECT_THAT(validate_artifact(bad).error().message, HasSubstr("tiers[1]"));
  }
  {
    OPTData bad = *base;
    bad.tiers[1] = bad.tiers[0];
    EXPECT_THAT(validate_artifact(bad).error().message, HasSubstr("duplicate"));
  }
  {
    OPTData bad = *base;
    bad.initial_tier = "COLD";
    EXPECT_THAT(validate_artifact(bad).error().message, HasSubstr("initial_tier"));
  }
  {
    OPTData bad = *base;
    bad.windows = OPTWindows{.train_start = 5, .split = 5, .end = 10};
    EXPECT_THAT(validate_artifact(bad).error().message, HasSubstr("windows"));
  }
}

TEST(Artifact, ValidatesRecencyConstraints) {
  auto base =
      parse_artifact<RecencyData>(read_fixture("artifact_recency_full.json"), kSchemaRecencyV1);
  ASSERT_TRUE(base.has_value());

  {
    RecencyData bad = *base;
    bad.schema = "rgw-tiering-algo/recency/v2";
    const auto res = parse_artifact<RecencyData>(*encode_artifact(bad), kSchemaRecencyV1);
    ASSERT_FALSE(res.has_value());
    EXPECT_THAT(res.error().message, HasSubstr("schema mismatch"));
  }
  {
    RecencyData bad = *base;
    bad.idle_days = {30};
    EXPECT_THAT(validate_artifact(bad).error().message, HasSubstr("idle_days length"));
  }
  {
    RecencyData bad = *base;
    bad.idle_days = {1, 90};
    EXPECT_THAT(validate_artifact(bad).error().message, HasSubstr("idle_days[0]"));
  }
  {
    RecencyData bad = *base;
    bad.idle_days = {30, 36501};
    EXPECT_THAT(validate_artifact(bad).error().message, HasSubstr("idle_days[1]"));
  }
  {
    RecencyData bad = *base;
    bad.idle_days = {30, 30};
    EXPECT_THAT(validate_artifact(bad).error().message, HasSubstr("strictly increasing"));
  }
  {
    RecencyData bad = *base;
    bad.min_object_size_bytes = -1;
    EXPECT_THAT(validate_artifact(bad).error().message, HasSubstr("min_object_size_bytes"));
  }
  {
    RecencyData bad = *base;
    bad.final_tier_fraction = {0.5, 0.5};
    EXPECT_THAT(validate_artifact(bad).error().message, HasSubstr("final_tier_fraction length"));
  }
  {
    RecencyData bad = *base;
    bad.train.eval_jobs = 1;
    EXPECT_THAT(validate_artifact(bad).error().message,
                HasSubstr("eval_jobs: must be 0 for recency"));
  }
  {
    RecencyData bad = *base;
    bad.test.eval = 0.25;
    EXPECT_THAT(validate_artifact(bad).error().message, HasSubstr("eval: must be 0 for recency"));
  }
  {
    RecencyData bad = *base;
    bad.by_class["decay"].train.tier_fraction = std::vector<double>{1.0, 0.0, 0.0};
    EXPECT_THAT(validate_artifact(bad).error().message,
                HasSubstr("by_class[decay].train.tier_fraction: must be null for recency"));
  }
  {
    RecencyData bad = *base;
    bad.by_class["decay"].test.cold_access_ratio = {0.1};
    EXPECT_THAT(validate_artifact(bad).error().message,
                HasSubstr("by_class[decay].test.cold_access_ratio"));
  }
  {
    WindowMetrics wm;
    wm.cold_access_ratio = {0.1, 0.2};
    const auto res = validate_window_metrics(wm, 3, MetricsLayer::kA, "cand.train");
    ASSERT_FALSE(res.has_value());
    EXPECT_THAT(res.error().message, HasSubstr("cand.train.tier_fraction"));
  }
  {
    WindowMetrics wm;
    wm.cold_access_ratio = {0.1, 0.2};
    wm.tier_fraction = std::vector<double>{1, 0};
    const auto res = validate_window_metrics(wm, 3, MetricsLayer::kB, "cand.train");
    ASSERT_FALSE(res.has_value());
    EXPECT_THAT(res.error().message, HasSubstr("must be null for layer B"));
  }
}

namespace {

int count_dir_entries(const std::filesystem::path& dir) {
  int count = 0;
  for (const auto& entry : std::filesystem::directory_iterator(dir)) {
    (void)entry;
    ++count;
  }
  return count;
}

ssize_t fail_write_enospc(int /*fd*/, const void* /*buf*/, std::size_t /*count*/) {
  errno = ENOSPC;
  return -1;
}

int fail_close_eio(int /*fd*/) {
  errno = EIO;
  return -1;
}

int fail_rename_eacces(const char* /*old_path*/, const char* /*new_path*/) {
  errno = EACCES;
  return -1;
}

}  // namespace

TEST(Artifact, WriteErrorsLeaveTargetUnchangedAndNoTempFiles) {
  auto opt = parse_artifact<OPTData>(read_fixture("artifact_opt_full.json"), kSchemaOptV3);
  ASSERT_TRUE(opt.has_value());

  TempDir tmp("artifact_write_err");
  const auto target = tmp.path() / "opt.json";
  ASSERT_TRUE(write_artifact(target, *opt).has_value());
  const std::string original = *read_file(target);

  // Non-finite numbers fail before touching disk.
  const double non_finite[] = {
      std::numeric_limits<double>::quiet_NaN(),
      std::numeric_limits<double>::infinity(),
      -std::numeric_limits<double>::infinity(),
  };
  for (const double bad_val : non_finite) {
    OPTData bad = *opt;
    bad.train.total = bad_val;
    const auto res = write_artifact(target, bad);
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(res.error().kind, ErrorKind::kInvalid);
    EXPECT_EQ(*read_file(target), original);
    EXPECT_EQ(count_dir_entries(tmp.path()), 1);
  }

  // Zero byte in path.
  EXPECT_FALSE(write_artifact(target.string() + std::string("\0x", 2), *opt).has_value());

  // Directory in the way of rename.
  const auto dir_target = tmp.path() / "subdir";
  std::filesystem::create_directory(dir_target);
  EXPECT_FALSE(write_artifact(dir_target, *opt).has_value());
  EXPECT_TRUE(std::filesystem::is_directory(dir_target));
  EXPECT_EQ(count_dir_entries(tmp.path()), 2);

  // Injected ENOSPC on write, EIO on close, EACCES on rename.
  for (const artifact_detail::AtomicWriteOps ops : {
           artifact_detail::AtomicWriteOps{.write_fn = &fail_write_enospc},
           artifact_detail::AtomicWriteOps{.close_fn = &fail_close_eio},
           artifact_detail::AtomicWriteOps{.rename_fn = &fail_rename_eacces},
       }) {
    const auto res = artifact_detail::write_file_atomic(target, "new-content\n", ops);
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(*read_file(target), original);
    EXPECT_EQ(count_dir_entries(tmp.path()), 2);
  }

  // Missing write permission on directory (skip when running as root).
  if (::geteuid() != 0) {
    const auto ro_dir = tmp.path() / "readonly";
    std::filesystem::create_directory(ro_dir);
    std::error_code ec;
    const auto rx_perms = std::filesystem::perms::owner_read | std::filesystem::perms::owner_exec;
    std::filesystem::permissions(ro_dir, rx_perms, std::filesystem::perm_options::replace, ec);
    ASSERT_FALSE(ec);
    const auto res = write_artifact(ro_dir / "opt.json", *opt);
    EXPECT_FALSE(res.has_value());
    EXPECT_EQ(count_dir_entries(ro_dir), 0);
    std::filesystem::permissions(ro_dir, std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::replace, ec);
  }
}

}  // namespace
}  // namespace tiering::algo
