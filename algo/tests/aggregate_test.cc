// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/algo/aggregate.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <sstream>
#include <string>
#include <vector>

#include "temp_dir.h"
#include "tiering/algo/trace.h"

namespace tiering::algo {
namespace {

TEST(Aggregate, BuildsDatasetSkippingZeroCountDaysAndChecksSize) {
  CountTrace tr;
  tr.meta.schema = "rgw-tiering-algo/trace/v2";
  tr.meta.source = "test";
  tr.meta.n_days = 5;
  tr.meta.n_objects = 2;
  tr.meta.trace_sha256 = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
  tr.rows = {
      {.id = "obj_0000001", .label_class = "decay", .counts = {3, 0, 1, 0, 4}},
      {.id = "obj_0000002", .label_class = "steady", .counts = {1, 2, 0, 0, 0}},
  };

  const std::int64_t size_bytes = 4096;
  const auto ds = build_dataset(tr, size_bytes);
  ASSERT_TRUE(ds.has_value()) << ds.error().message;

  EXPECT_EQ(ds->config.start_day, 0);
  EXPECT_EQ(ds->config.n_days, 5);
  ASSERT_EQ(ds->objects.size(), 2U);

  const auto& obj1 = ds->objects[0];
  EXPECT_EQ(obj1.id, "obj_0000001");
  EXPECT_EQ(obj1.index, 0);
  EXPECT_EQ(obj1.label_class, "decay");
  EXPECT_EQ(obj1.create_day, 0);
  EXPECT_EQ(obj1.end_day, 5);
  EXPECT_EQ(obj1.size, size_bytes);
  EXPECT_EQ(obj1.accesses, (std::vector<DayCount>{{0, 3}, {2, 1}, {4, 4}}));

  const auto& obj2 = ds->objects[1];
  EXPECT_EQ(obj2.id, "obj_0000002");
  EXPECT_EQ(obj2.index, 1);
  EXPECT_EQ(obj2.label_class, "steady");
  EXPECT_EQ(obj2.create_day, 0);
  EXPECT_EQ(obj2.end_day, 5);
  EXPECT_EQ(obj2.size, size_bytes);
  EXPECT_EQ(obj2.accesses, (std::vector<DayCount>{{0, 1}, {1, 2}}));

  EXPECT_FALSE(build_dataset(tr, 0).has_value());
  EXPECT_FALSE(build_dataset(tr, -10).has_value());
}

TEST(Aggregate, MatchesGoTinyTraceGolden) {
  const std::filesystem::path fixture_dir(TIERING_ALGO_FIXTURE_DIR);
  const auto tr = load_trace(fixture_dir / "go_tiny_trace" / "trace.csv.gz", 0);
  ASSERT_TRUE(tr.has_value()) << tr.error().message;

  const auto ds = build_dataset(*tr, 1048576);
  ASSERT_TRUE(ds.has_value()) << ds.error().message;

  std::ifstream in(fixture_dir / "go_aggregate_golden.txt");
  ASSERT_TRUE(in.is_open());

  std::string line;
  ASSERT_TRUE(std::getline(in, line));
  {
    std::istringstream iss(line);
    std::string kind;
    std::int64_t n_days = 0;
    std::size_t n_objects = 0;
    std::int64_t size = 0;
    std::string sha;
    ASSERT_TRUE(iss >> kind >> n_days >> n_objects >> size >> sha);
    EXPECT_EQ(kind, "hdr");
    EXPECT_EQ(ds->config.n_days, n_days);
    ASSERT_EQ(ds->objects.size(), n_objects);
    EXPECT_EQ(ds->meta.trace_sha256, sha);
    EXPECT_EQ(size, 1048576);
  }

  for (std::size_t i = 0; i < ds->objects.size(); ++i) {
    ASSERT_TRUE(std::getline(in, line));
    std::istringstream iss(line);
    std::string kind;
    std::int32_t index = 0;
    std::string id;
    std::string cls;
    std::int64_t create_day = 0;
    std::int64_t end_day = 0;
    std::int64_t size = 0;
    std::size_t n_accesses = 0;
    ASSERT_TRUE(iss >> kind >> index >> id >> cls >> create_day >> end_day >> size >> n_accesses)
        << line;
    const auto& obj = ds->objects[i];
    EXPECT_EQ(obj.index, index);
    EXPECT_EQ(obj.id, id);
    EXPECT_EQ(obj.label_class, cls);
    EXPECT_EQ(obj.create_day, create_day);
    EXPECT_EQ(obj.end_day, end_day);
    EXPECT_EQ(obj.size, size);
    ASSERT_EQ(obj.accesses.size(), n_accesses);
    for (std::size_t j = 0; j < n_accesses; ++j) {
      std::string pair;
      ASSERT_TRUE(iss >> pair);
      const auto colon = pair.find(':');
      ASSERT_NE(colon, std::string::npos);
      EXPECT_EQ(obj.accesses[j].day, std::stoll(pair.substr(0, colon)));
      EXPECT_EQ(obj.accesses[j].count,
                static_cast<std::uint32_t>(std::stoul(pair.substr(colon + 1))));
    }
  }
  EXPECT_FALSE(std::getline(in, line));
}

TEST(Aggregate, EnforcesMaxObjectsAndRowCountMismatchInTraceLoader) {
  TempDir dir("agg_limits");
  const std::string csv =
      "object_id,class,y_0,y_1\n"
      "obj_0000001,decay,1,2\n"
      "obj_0000002,decay,3,4\n";
  const auto sha = bytes_sha256(csv);
  ASSERT_TRUE(sha.has_value());

  const auto write_case = [&](const std::string& name, std::int64_t n_objects) {
    const auto case_dir = dir.path() / name;
    std::filesystem::create_directories(case_dir);
    {
      std::ofstream out(case_dir / "trace.csv", std::ios::binary);
      out << csv;
    }
    {
      std::ofstream out(case_dir / "trace.meta.json", std::ios::binary);
      out << "{\n"
          << "  \"schema\": \"rgw-tiering-algo/trace/v2\",\n"
          << "  \"source\": \"test\",\n"
          << "  \"n_days\": 2,\n"
          << "  \"n_objects\": " << n_objects << ",\n"
          << "  \"trace_sha256\": \"" << *sha << "\"\n"
          << "}\n";
    }
    return case_dir / "trace.csv";
  };

  const auto err1 = load_trace(write_case("over_max_objects", 10), 5);
  ASSERT_FALSE(err1.has_value());
  EXPECT_TRUE(err1.error().message.starts_with("line 0: n_objects 10 exceeds max_objects 5"))
      << err1.error().message;

  const auto err2 = load_trace(write_case("more_rows_than_meta", 1), 100);
  ASSERT_FALSE(err2.has_value());
  EXPECT_TRUE(err2.error().message.starts_with("line 3: object count exceeds meta.n_objects 1"))
      << err2.error().message;
}

}  // namespace
}  // namespace tiering::algo
