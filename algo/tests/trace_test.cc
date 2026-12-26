// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/algo/trace.h"

#include <gtest/gtest.h>
#include <zconf.h>
#include <zlib.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <limits>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "tiering/error.h"
#include "tiering/go_json.h"

namespace tiering::algo {
namespace {

class TempDir {
 public:
  explicit TempDir(std::string_view tag) {
    static std::uint64_t seq = 0;
    path_ = std::filesystem::temp_directory_path() /
            ("tiering_trace_test_" + std::string(tag) + "_" + std::to_string(++seq));
    std::filesystem::remove_all(path_);
    std::filesystem::create_directories(path_);
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;
  TempDir(TempDir&&) = delete;
  TempDir& operator=(TempDir&&) = delete;
  ~TempDir() { std::filesystem::remove_all(path_); }
  const std::filesystem::path& path() const { return path_; }

 private:
  std::filesystem::path path_;
};

void write_file(const std::filesystem::path& path, const std::string& data) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  ASSERT_TRUE(out.is_open()) << path;
  out.write(data.data(), static_cast<std::streamsize>(data.size()));
  ASSERT_TRUE(out.good()) << path;
}

std::string gzip_deterministic(const std::string& input) {
  z_stream zs{};
  EXPECT_EQ(
      deflateInit2(&zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 16 + MAX_WBITS, 8, Z_DEFAULT_STRATEGY),
      Z_OK);
  gz_header hdr{};
  hdr.os = 255;
  EXPECT_EQ(deflateSetHeader(&zs, &hdr), Z_OK);

  zs.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(input.data()));
  zs.avail_in = static_cast<uInt>(input.size());

  std::string out;
  std::array<char, 4096> buf{};
  int rc = Z_OK;
  do {
    zs.next_out = reinterpret_cast<Bytef*>(buf.data());
    zs.avail_out = static_cast<uInt>(buf.size());
    rc = deflate(&zs, Z_FINISH);
    EXPECT_TRUE(rc == Z_OK || rc == Z_STREAM_END);
    out.append(buf.data(), buf.size() - zs.avail_out);
  } while (rc != Z_STREAM_END);
  deflateEnd(&zs);
  return out;
}

std::string make_meta(std::int64_t n_days, std::int64_t n_objects, const std::string& sha) {
  const auto doc = GoJson::object({
      {"schema", std::string(kTraceSchemaV2)},
      {"source", "test"},
      {"n_days", n_days},
      {"n_objects", n_objects},
      {"trace_sha256", sha},
  });
  return *go_json_dump(doc, true) + "\n";
}

TEST(Trace, RejectsHeaderShaAndLimitErrorsWithLineNumbers) {
  struct Case {
    std::string name;
    std::string header;
    std::vector<std::string> data_lines;
    std::int64_t n_days;
    std::int64_t n_objects;
    std::int64_t max_objects;
    bool bad_sha;
    bool empty_file;
    std::string expect_prefix;
  };
  const std::vector<Case> cases = {
      {"header_missing_col",
       "object_id,class,y_0",
       {"obj_0000001,decay,1,2"},
       2,
       1,
       100000,
       false,
       false,
       "line 1:"},
      {"header_wrong_name",
       "object_id,class,x_0,y_1",
       {"obj_0000001,decay,1,2"},
       2,
       1,
       100000,
       false,
       false,
       "line 1:"},
      {"header_wrong_col_count",
       "object_id,class,y_0,y_1,y_2",
       {"obj_0000001,decay,1,2,3"},
       2,
       1,
       100000,
       false,
       false,
       "line 1:"},
      {"empty_file", "", {}, 2, 1, 100000, false, true, "line 1: missing header"},
      {"sha256_mismatch",
       "object_id,class,y_0,y_1",
       {"obj_0000001,decay,1,2"},
       2,
       1,
       100000,
       true,
       false,
       "line 0: trace_sha256 mismatch"},
      {"max_objects_exceeded_meta",
       "object_id,class,y_0,y_1",
       {"obj_0000001,decay,1,2"},
       2,
       10,
       5,
       false,
       false,
       "line 0: n_objects 10 exceeds max_objects 5"},
      {"max_objects_exceeded_data",
       "object_id,class,y_0,y_1",
       {"obj_0000001,decay,1,2", "obj_0000002,decay,3,4"},
       2,
       2,
       1,
       false,
       false,
       "line 0: n_objects 2 exceeds max_objects 1"},
  };

  for (const auto& tc : cases) {
    SCOPED_TRACE(tc.name);
    TempDir dir(tc.name);
    std::string content;
    if (!tc.empty_file) {
      content += tc.header + "\n";
      for (const auto& line : tc.data_lines) {
        content += line + "\n";
      }
    }
    const auto tmp_path = dir.path() / "trace.csv";
    write_file(tmp_path, content);
    auto sha = file_sha256(tmp_path);
    ASSERT_TRUE(sha.has_value());
    if (tc.bad_sha) {
      *sha = std::string(64, '0');
    }
    write_file(dir.path() / "trace.meta.json", make_meta(tc.n_days, tc.n_objects, *sha));

    const auto loaded = load_trace(tmp_path, tc.max_objects);
    ASSERT_FALSE(loaded.has_value());
    EXPECT_EQ(loaded.error().message.rfind(tc.expect_prefix, 0), 0U)
        << "got: " << loaded.error().message;
  }
}

TEST(Trace, RejectsRowValidationErrorsWithLineNumbers) {
  struct Case {
    std::string name;
    std::vector<std::string> lines;
    std::int64_t n_objects;
    std::string expect_prefix;
  };
  const std::vector<Case> cases = {
      {"no_data_rows", {}, 1, "line 2: no data rows"},
      {"empty_line", {""}, 1, "line 2: unexpected empty line"},
      {"too_many_rows", {"obj_1,decay,1,0", "obj_2,decay,1,0"}, 1, "line 3: object count exceeds"},
      {"too_few_rows", {"obj_1,decay,1,0"}, 2, "line 3: object count 1 does not match meta 2"},
      {"wrong_cols", {"obj_1,decay,1"}, 1, "line 2: expected 4 columns, got 3"},
      {"bad_id", {"obj 1,decay,1,0"}, 1, "line 2: invalid object_id"},
      {"duplicate_id", {"obj_1,decay,1,0", "obj_1,decay,1,0"}, 2, "line 3: duplicate object_id"},
      {"decreasing_id", {"obj_2,decay,1,0", "obj_1,decay,1,0"}, 2, "line 3: decreasing object_id"},
      {"bad_class", {"obj_1,Decay,1,0"}, 1, "line 2: invalid class"},
      {"empty_count", {"obj_1,decay,1,"}, 1, "line 2: invalid count"},
      {"leading_zero", {"obj_1,decay,01,0"}, 1, "line 2: invalid count \"01\": leading zero"},
      {"overflow_count", {"obj_1,decay,1,4294967296"}, 1, "line 2: invalid count"},
      {"zero_y0", {"obj_1,decay,0,5"}, 1, "line 2: y_0 must be >= 1, got 0"},
  };

  for (const auto& tc : cases) {
    SCOPED_TRACE(tc.name);
    TempDir dir("row_" + tc.name);
    std::string csv = "object_id,class,y_0,y_1\n";
    for (const auto& l : tc.lines) {
      csv += l + "\n";
    }
    const auto path = dir.path() / "trace.csv";
    write_file(path, csv);
    const auto sha = file_sha256(path);
    ASSERT_TRUE(sha.has_value());
    write_file(dir.path() / "trace.meta.json", make_meta(2, tc.n_objects, *sha));

    const auto loaded = load_trace(path, 100);
    ASSERT_FALSE(loaded.has_value());
    EXPECT_EQ(loaded.error().message.rfind(tc.expect_prefix, 0), 0U)
        << "got: " << loaded.error().message;
  }
}

TEST(Trace, LoadsIdenticalTraceFromPlainAndGzipCsv) {
  TempDir root("plain_vs_gz");
  const std::string csv =
      "object_id,class,y_0,y_1,y_2\n"
      "obj_0000001,decay,5,2,0\n"
      "obj_0000002,steady,1,1,1\n";

  const auto plain_dir = root.path() / "plain";
  std::filesystem::create_directories(plain_dir);
  const auto plain_path = plain_dir / "trace.csv";
  write_file(plain_path, csv);
  const auto plain_sha = file_sha256(plain_path);
  ASSERT_TRUE(plain_sha.has_value());
  write_file(plain_dir / "trace.meta.json", make_meta(3, 2, *plain_sha));

  const auto gz_dir = root.path() / "gz";
  std::filesystem::create_directories(gz_dir);
  const std::string gz = gzip_deterministic(csv);
  const auto gz_path = gz_dir / "trace.csv.gz";
  write_file(gz_path, gz);
  const auto gz_sha = file_sha256(gz_path);
  ASSERT_TRUE(gz_sha.has_value());
  write_file(gz_dir / "trace.meta.json", make_meta(3, 2, *gz_sha));

  const auto tr_plain = load_trace(plain_path, 100);
  const auto tr_gz = load_trace(gz_path, 100);
  ASSERT_TRUE(tr_plain.has_value()) << tr_plain.error().message;
  ASSERT_TRUE(tr_gz.has_value()) << tr_gz.error().message;

  EXPECT_EQ(tr_plain->meta.n_days, tr_gz->meta.n_days);
  EXPECT_EQ(tr_plain->meta.n_objects, tr_gz->meta.n_objects);
  ASSERT_EQ(tr_plain->rows.size(), tr_gz->rows.size());
  for (std::size_t i = 0; i < tr_plain->rows.size(); ++i) {
    EXPECT_EQ(tr_plain->rows[i].id, tr_gz->rows[i].id);
    EXPECT_EQ(tr_plain->rows[i].label_class, tr_gz->rows[i].label_class);
    EXPECT_EQ(tr_plain->rows[i].counts, tr_gz->rows[i].counts);
  }
}

TEST(Trace, RejectsInvalidMetaFields) {
  const std::string valid_sha = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
  const nlohmann::json valid = nlohmann::json::parse(make_meta(5, 10, valid_sha));

  auto expect_meta_err = [&](const std::string& name, const std::string& content) {
    SCOPED_TRACE(name);
    TempDir dir("meta_" + name);
    const auto path = dir.path() / "trace.meta.json";
    write_file(path, content);
    EXPECT_FALSE(load_trace_meta(path).has_value());
  };

  for (const std::string field : {"schema", "source", "n_days", "n_objects", "trace_sha256"}) {
    auto missing = valid;
    missing.erase(field);
    expect_meta_err("missing_" + field, missing.dump());

    auto nulled = valid;
    nulled[field] = nullptr;
    expect_meta_err("null_" + field, nulled.dump());
  }

  for (const auto& [name, key, val] :
       std::vector<std::tuple<std::string, std::string, nlohmann::json>>{
           {"unknown_day_seconds", "day_seconds", 86400},
           {"unknown_labels_file", "labels_file", "labels.csv"},
           {"unknown_random_key", "extra_key", "x"},
           {"invalid_schema_v1", "schema", "rgw-tiering-algo/trace/v1"},
           {"invalid_schema_other", "schema", "unknown/v2"},
           {"n_days_zero", "n_days", 0},
           {"n_days_too_large", "n_days", 100001},
           {"n_objects_zero", "n_objects", 0},
           {"sha_short", "trace_sha256", "abc123"},
           {"sha_uppercase", "trace_sha256",
            "0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF"},
           {"blank_source", "source", "   "},
       }) {
    auto mutated = valid;
    mutated[key] = val;
    expect_meta_err(name, mutated.dump());
  }

  expect_meta_err("trailing_data", make_meta(5, 10, valid_sha) + "{}");
}

TEST(Trace, RejectsHugeMetaObjectCountWithoutThrowing) {
  TempDir dir("huge_meta");
  const std::string csv = "object_id,class,y_0\n";
  const auto path = dir.path() / "trace.csv";
  write_file(path, csv);
  const auto sha = file_sha256(path);
  ASSERT_TRUE(sha.has_value());
  write_file(dir.path() / "trace.meta.json",
             make_meta(1, std::numeric_limits<std::int64_t>::max(), *sha));

  const auto loaded = load_trace(path, std::numeric_limits<std::int64_t>::max());
  ASSERT_FALSE(loaded.has_value());
  EXPECT_EQ(loaded.error().message.rfind("line 2: no data rows", 0), 0U)
      << "got: " << loaded.error().message;
}

TEST(Trace, RejectsOversizedLineBeforeSplitting) {
  TempDir dir("long_line");
  const std::string csv = "object_id,class,y_0\n" + std::string(60000, ',') + "\n";
  const auto path = dir.path() / "trace.csv";
  write_file(path, csv);
  const auto sha = file_sha256(path);
  ASSERT_TRUE(sha.has_value());
  write_file(dir.path() / "trace.meta.json", make_meta(1, 1, *sha));

  const auto loaded = load_trace(path, 10);
  ASSERT_FALSE(loaded.has_value());
  EXPECT_EQ(
      loaded.error().message.rfind("line 2: read error: line exceeds maximum allowed length", 0),
      0U)
      << "got: " << loaded.error().message;
}

TEST(Trace, RejectsTrailingCarriageReturnFloodBeforeAppending) {
  TempDir dir("cr_flood");
  const std::string csv = "object_id,class,y_0\nobj_1,decay,1" + std::string(100000, '\r') + "\n";
  const auto path = dir.path() / "trace.csv";
  write_file(path, csv);
  const auto sha = file_sha256(path);
  ASSERT_TRUE(sha.has_value());
  write_file(dir.path() / "trace.meta.json", make_meta(1, 1, *sha));

  const auto loaded = load_trace(path, 10);
  ASSERT_FALSE(loaded.has_value());
  EXPECT_EQ(
      loaded.error().message.rfind("line 2: read error: line exceeds maximum allowed length", 0),
      0U)
      << "got: " << loaded.error().message;
}

TEST(Trace, ReportsGzipHeaderCrcAndTruncationAtGoLinesAndReadsMultiMember) {
  {
    TempDir dir("empty_gz");
    const auto path = dir.path() / "trace.csv.gz";
    write_file(path, "");
    const auto sha = file_sha256(path);
    ASSERT_TRUE(sha.has_value());
    write_file(dir.path() / "trace.meta.json", make_meta(1, 1, *sha));

    const auto loaded = load_trace(path, 10);
    ASSERT_FALSE(loaded.has_value());
    EXPECT_EQ(loaded.error().message.rfind("line 0:", 0), 0U) << "got: " << loaded.error().message;
  }

  {
    TempDir dir("header_only_gz");
    const std::string hdr("\x1f\x8b\x08\x00\x00\x00\x00\x00\x00\xff", 10);
    const auto path = dir.path() / "trace.csv.gz";
    write_file(path, hdr);
    const auto sha = file_sha256(path);
    ASSERT_TRUE(sha.has_value());
    write_file(dir.path() / "trace.meta.json", make_meta(1, 1, *sha));

    const auto loaded = load_trace(path, 10);
    ASSERT_FALSE(loaded.has_value());
    EXPECT_EQ(loaded.error().message.rfind("line 1: read error:", 0), 0U)
        << "got: " << loaded.error().message;
  }

  {
    TempDir dir("plain_named_gz");
    const std::string content = "object_id,class,y_0\nobj_1,decay,1\n";
    const auto path = dir.path() / "trace.csv.gz";
    write_file(path, content);
    const auto sha = file_sha256(path);
    ASSERT_TRUE(sha.has_value());
    write_file(dir.path() / "trace.meta.json", make_meta(1, 1, *sha));

    const auto loaded = load_trace(path, 10);
    ASSERT_FALSE(loaded.has_value());
    EXPECT_EQ(loaded.error().message.rfind("line 0:", 0), 0U) << "got: " << loaded.error().message;
  }

  {
    TempDir dir("bad_crc_gz");
    std::string gz = gzip_deterministic("object_id,class,y_0\nobj_1,decay,1\n");
    ASSERT_GE(gz.size(), 8U);
    gz[gz.size() - 8] = static_cast<char>(static_cast<unsigned char>(gz[gz.size() - 8]) ^ 0xffU);
    const auto path = dir.path() / "trace.csv.gz";
    write_file(path, gz);
    const auto sha = file_sha256(path);
    ASSERT_TRUE(sha.has_value());
    write_file(dir.path() / "trace.meta.json", make_meta(1, 1, *sha));

    const auto loaded = load_trace(path, 10);
    ASSERT_FALSE(loaded.has_value());
    EXPECT_EQ(loaded.error().message.rfind("line 3: read error:", 0), 0U)
        << "got: " << loaded.error().message;
  }

  {
    TempDir dir("truncated_gz");
    std::string gz = gzip_deterministic("object_id,class,y_0\nobj_1,decay,1\n");
    ASSERT_GT(gz.size(), 12U);
    gz.resize(gz.size() - 10U);
    const auto path = dir.path() / "trace.csv.gz";
    write_file(path, gz);
    const auto sha = file_sha256(path);
    ASSERT_TRUE(sha.has_value());
    write_file(dir.path() / "trace.meta.json", make_meta(1, 1, *sha));

    const auto loaded = load_trace(path, 10);
    ASSERT_FALSE(loaded.has_value());
    EXPECT_EQ(loaded.error().message.rfind("line 2: read error:", 0), 0U)
        << "got: " << loaded.error().message;
  }

  {
    TempDir dir("multi_member_gz");
    const std::string gz = gzip_deterministic("object_id,class,y_0\nobj_1,decay,3\n") +
                           gzip_deterministic("obj_2,steady,5\n");
    const auto path = dir.path() / "trace.csv.gz";
    write_file(path, gz);
    const auto sha = file_sha256(path);
    ASSERT_TRUE(sha.has_value());
    write_file(dir.path() / "trace.meta.json", make_meta(1, 2, *sha));

    const auto loaded = load_trace(path, 10);
    ASSERT_TRUE(loaded.has_value()) << loaded.error().message;
    ASSERT_EQ(loaded->rows.size(), 2U);
    EXPECT_EQ(loaded->rows[0].id, "obj_1");
    EXPECT_EQ(loaded->rows[0].counts[0], 3U);
    EXPECT_EQ(loaded->rows[1].id, "obj_2");
    EXPECT_EQ(loaded->rows[1].counts[0], 5U);
  }
}

TEST(Trace, LoadsTraceWrittenByGo) {
  const std::filesystem::path gz_path =
      std::filesystem::path(TIERING_ALGO_FIXTURE_DIR) / "go_tiny_trace" / "trace.csv.gz";
  const auto loaded = load_trace(gz_path, 100);
  ASSERT_TRUE(loaded.has_value()) << loaded.error().message;
  EXPECT_EQ(loaded->meta.schema, kTraceSchemaV2);
  EXPECT_EQ(loaded->meta.source, "synthetic");
  EXPECT_EQ(loaded->meta.n_objects, 50);
  EXPECT_EQ(loaded->meta.n_days, 20);
  const auto seed = loaded->meta.seed;
  ASSERT_TRUE(seed.has_value());
  EXPECT_EQ(seed.value_or(0), 101);
  ASSERT_EQ(loaded->rows.size(), 50U);
  for (std::size_t i = 0; i < loaded->rows.size(); ++i) {
    EXPECT_GE(loaded->rows[i].counts[0], 1U);
    if (i > 0) {
      EXPECT_LT(loaded->rows[i - 1].id, loaded->rows[i].id);
    }
  }
}

}  // namespace
}  // namespace tiering::algo
