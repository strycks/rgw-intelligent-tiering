// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/algo/gen.h"

#include <gtest/gtest.h>
#include <openssl/evp.h>
#include <openssl/types.h>
#include <sys/stat.h>
#include <zconf.h>
#include <zlib.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <ios>
#include <iterator>
#include <memory>
#include <nlohmann/json.hpp>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "tiering/algo/dist.h"
#include "tiering/algo/go_rand.h"
#include "tiering/algo/trace.h"
#include "tiering/error.h"
#include "tiering/go_math.h"

namespace tiering::algo {
namespace {

class TempDir {
 public:
  explicit TempDir(std::string_view tag) {
    static std::uint64_t seq = 0;
    path_ = std::filesystem::temp_directory_path() /
            ("tiering_gen_test_" + std::string(tag) + "_" + std::to_string(++seq));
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

std::filesystem::path example_path(const std::string& name) {
  return std::filesystem::path(TIERING_ALGO_EXAMPLE_DIR) / "synthetic" / name;
}

std::string read_file_bytes(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  EXPECT_TRUE(in.is_open()) << path;
  return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

void write_file_bytes(const std::filesystem::path& path, const std::string& data) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  ASSERT_TRUE(out.is_open()) << path;
  out.write(data.data(), static_cast<std::streamsize>(data.size()));
  ASSERT_TRUE(out.good()) << path;
}

// Decompresses a .gz file and returns the SHA-256 hex digest of its uncompressed content.
Result<std::string> gunzip_sha256(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in.is_open()) {
    return fail(ErrorKind::kNotFound, "open failed: " + path.string());
  }
  z_stream zs{};
  if (inflateInit2(&zs, 16 + MAX_WBITS) != Z_OK) {
    return fail(ErrorKind::kInvalid, "inflateInit2 failed");
  }
  struct Guard {
    z_stream* zs;
    explicit Guard(z_stream* stream) : zs(stream) {}
    Guard(const Guard&) = delete;
    Guard& operator=(const Guard&) = delete;
    Guard(Guard&&) = delete;
    Guard& operator=(Guard&&) = delete;
    ~Guard() { inflateEnd(zs); }
  } guard{&zs};

  using CtxPtr = std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)>;
  CtxPtr ctx(EVP_MD_CTX_new(), &EVP_MD_CTX_free);
  if (!ctx || EVP_DigestInit_ex(ctx.get(), EVP_sha256(), nullptr) != 1) {
    return fail(ErrorKind::kPermanent, "EVP init failed");
  }

  std::array<char, std::size_t{64} * 1024U> in_buf{};
  std::array<char, std::size_t{64} * 1024U> out_buf{};
  bool done = false;
  while (!done) {
    if (zs.avail_in == 0) {
      in.read(in_buf.data(), static_cast<std::streamsize>(in_buf.size()));
      const auto n = in.gcount();
      if (n == 0) {
        return fail(ErrorKind::kInvalid, "truncated gzip stream");
      }
      zs.next_in = reinterpret_cast<Bytef*>(in_buf.data());
      zs.avail_in = static_cast<uInt>(n);
    }
    zs.next_out = reinterpret_cast<Bytef*>(out_buf.data());
    zs.avail_out = static_cast<uInt>(out_buf.size());
    const int rc = inflate(&zs, Z_NO_FLUSH);
    if (rc != Z_OK && rc != Z_STREAM_END) {
      return fail(ErrorKind::kInvalid, "inflate failed");
    }
    const std::size_t produced = out_buf.size() - zs.avail_out;
    if (produced > 0) {
      if (EVP_DigestUpdate(ctx.get(), out_buf.data(), produced) != 1) {
        return fail(ErrorKind::kPermanent, "EVP_DigestUpdate failed");
      }
    }
    if (rc == Z_STREAM_END) {
      done = true;
    }
  }

  std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
  unsigned int len = 0;
  if (EVP_DigestFinal_ex(ctx.get(), digest.data(), &len) != 1) {
    return fail(ErrorKind::kPermanent, "EVP_DigestFinal_ex failed");
  }
  constexpr std::string_view kHex = "0123456789abcdef";
  std::string out;
  out.reserve(static_cast<std::size_t>(len) * 2U);
  for (unsigned int i = 0; i < len; ++i) {
    out.push_back(kHex[digest[i] >> 4]);
    out.push_back(kHex[digest[i] & 0x0fU]);
  }
  return out;
}

struct FaultState {
  int gz_opens = 0;
  int meta_opens = 0;
  int write_calls = 0;
  int flush_calls = 0;
  int close_calls = 0;
};

class DelegatingFaultWriter final : public FileWriter {
 public:
  DelegatingFaultWriter(const std::filesystem::path& path, std::string target_file,
                        std::string fail_stage, int fail_write_ordinal, FaultState& state)
      : filename_(path.filename().string()),
        target_file_(std::move(target_file)),
        fail_stage_(std::move(fail_stage)),
        fail_write_ordinal_(fail_write_ordinal),
        state_(state),
        stream_(path, std::ios::binary | std::ios::trunc) {
    if (filename_ == "trace.csv.gz") {
      ++state_.gz_opens;
    } else if (filename_ == "trace.meta.json") {
      ++state_.meta_opens;
    }
  }

  Result<void> write(std::string_view data) override {
    if (filename_ == target_file_) {
      ++state_.write_calls;
      if (fail_stage_ == "write" && state_.write_calls == fail_write_ordinal_) {
        std::string msg = "injected write #";
        msg.append(std::to_string(fail_write_ordinal_));
        msg.append(" error on ");
        msg.append(filename_);
        return fail(ErrorKind::kTransient, std::move(msg));
      }
    }
    stream_.write(data.data(), static_cast<std::streamsize>(data.size()));
    if (!stream_.good()) {
      return fail(ErrorKind::kTransient, "underlying write failed on " + filename_);
    }
    return {};
  }

  Result<void> flush() override {
    if (filename_ == target_file_) {
      ++state_.flush_calls;
      if (fail_stage_ == "flush") {
        return fail(ErrorKind::kTransient, "injected flush error on " + filename_);
      }
    }
    stream_.flush();
    if (!stream_.good()) {
      return fail(ErrorKind::kTransient, "underlying flush failed on " + filename_);
    }
    return {};
  }

  Result<void> close() override {
    if (filename_ == target_file_) {
      ++state_.close_calls;
      if (fail_stage_ == "close") {
        stream_.close();
        return fail(ErrorKind::kTransient, "injected close error on " + filename_);
      }
    }
    if (stream_.is_open()) {
      stream_.flush();
      const bool ok = stream_.good();
      stream_.close();
      if (!ok || stream_.fail()) {
        return fail(ErrorKind::kTransient, "underlying close failed on " + filename_);
      }
    }
    return {};
  }

 private:
  std::string filename_;
  std::string target_file_;
  std::string fail_stage_;
  int fail_write_ordinal_ = 0;
  FaultState& state_;
  std::ofstream stream_;
};

TEST(Dist, MatchesGoGoldenVectorsBitForBit) {
  const std::string path = std::string(TIERING_ALGO_FIXTURE_DIR) + "/go_dist_golden.txt";
  std::ifstream in(path);
  ASSERT_TRUE(in.is_open()) << path;

  std::size_t records = 0;
  std::string line;
  while (std::getline(in, line)) {
    if (line.empty() || line[0] == '#') {
      continue;
    }
    std::istringstream ss(line);
    char kind = 0;
    std::uint64_t s1 = 0;
    std::uint64_t s2 = 0;
    ASSERT_TRUE(ss >> kind >> std::hex >> s1 >> s2) << line;
    GoRand rng(s1, s2);

    if (kind == 'P') {
      std::uint64_t lam_b = 0;
      std::size_t count = 0;
      ASSERT_TRUE(ss >> std::hex >> lam_b >> std::dec >> count) << line;
      const double lam = std::bit_cast<double>(lam_b);
      for (std::size_t i = 0; i < count; ++i) {
        std::int64_t expected = 0;
        ASSERT_TRUE(ss >> expected) << line;
        const auto got = sample_poisson(lam, rng);
        ASSERT_TRUE(got.has_value()) << got.error().message;
        EXPECT_EQ(*got, expected) << "Poisson mismatch at " << i << ": " << line;
      }
    } else if (kind == 'L') {
      std::uint64_t mu_b = 0;
      std::uint64_t sigma_b = 0;
      std::size_t count = 0;
      ASSERT_TRUE(ss >> std::hex >> mu_b >> sigma_b >> std::dec >> count) << line;
      const double mu = std::bit_cast<double>(mu_b);
      const double sigma = std::bit_cast<double>(sigma_b);
      for (std::size_t i = 0; i < count; ++i) {
        std::uint64_t expected = 0;
        ASSERT_TRUE(ss >> std::hex >> expected) << line;
        EXPECT_EQ(std::bit_cast<std::uint64_t>(sample_lognormal(mu, sigma, rng)), expected)
            << "Lognormal mismatch at " << i << ": " << line;
      }
    } else if (kind == 'A') {
      std::uint64_t xm_b = 0;
      std::uint64_t alpha_b = 0;
      std::size_t count = 0;
      ASSERT_TRUE(ss >> std::hex >> xm_b >> alpha_b >> std::dec >> count) << line;
      const double xm = std::bit_cast<double>(xm_b);
      const double alpha = std::bit_cast<double>(alpha_b);
      for (std::size_t i = 0; i < count; ++i) {
        std::uint64_t expected = 0;
        ASSERT_TRUE(ss >> std::hex >> expected) << line;
        EXPECT_EQ(std::bit_cast<std::uint64_t>(sample_pareto(xm, alpha, rng)), expected)
            << "Pareto mismatch at " << i << ": " << line;
      }
    } else if (kind == 'G') {
      std::uint64_t mean_b = 0;
      std::size_t count = 0;
      ASSERT_TRUE(ss >> std::hex >> mean_b >> std::dec >> count) << line;
      const double mean = std::bit_cast<double>(mean_b);
      for (std::size_t i = 0; i < count; ++i) {
        std::int64_t expected = 0;
        ASSERT_TRUE(ss >> expected) << line;
        const auto got = sample_geometric(mean, rng);
        ASSERT_TRUE(got.has_value()) << got.error().message;
        EXPECT_EQ(*got, expected) << "Geometric mismatch at " << i << ": " << line;
      }
    } else {
      FAIL() << "unexpected kind: " << kind;
    }
    ++records;
  }
  EXPECT_GT(records, 0U);
}

TEST(Gen, IdenticalConfigProducesByteIdenticalOutputs) {
  const auto loaded = load_generator_config(example_path("tiny.json"));
  ASSERT_TRUE(loaded.has_value()) << loaded.error().message;

  TempDir root("deterministic");
  const auto dir1 = root.path() / "run1";
  const auto dir2 = root.path() / "run2";

  const auto meta1 = generate_trace(loaded->config, loaded->sha256, dir1);
  const auto meta2 = generate_trace(loaded->config, loaded->sha256, dir2);
  ASSERT_TRUE(meta1.has_value()) << meta1.error().message;
  ASSERT_TRUE(meta2.has_value()) << meta2.error().message;
  EXPECT_EQ(meta1->trace_sha256, meta2->trace_sha256);

  EXPECT_EQ(read_file_bytes(dir1 / "trace.csv.gz"), read_file_bytes(dir2 / "trace.csv.gz"));
  EXPECT_EQ(read_file_bytes(dir1 / "trace.meta.json"), read_file_bytes(dir2 / "trace.meta.json"));

  // Verify deterministic gzip header: MTIME == 0, OS == 255, no FEXTRA/FNAME/FCOMMENT.
  const std::string gz = read_file_bytes(dir1 / "trace.csv.gz");
  ASSERT_GE(gz.size(), 10U);
  EXPECT_EQ(static_cast<unsigned char>(gz[0]), 0x1fU);
  EXPECT_EQ(static_cast<unsigned char>(gz[1]), 0x8bU);
  EXPECT_EQ(static_cast<unsigned char>(gz[3]), 0x00U);  // FLG: no name, comment, extra
  EXPECT_EQ(gz[4], 0);
  EXPECT_EQ(gz[5], 0);
  EXPECT_EQ(gz[6], 0);
  EXPECT_EQ(gz[7], 0);
  EXPECT_EQ(static_cast<unsigned char>(gz[9]), 255U);
}

TEST(Gen, DifferentSeedChangesTrace) {
  const auto loaded = load_generator_config(example_path("tiny.json"));
  ASSERT_TRUE(loaded.has_value());

  TempDir root("seed_diff");
  const auto meta1 = generate_trace(loaded->config, loaded->sha256, root.path() / "s1");
  ASSERT_TRUE(meta1.has_value());

  GeneratorConfig cfg2 = loaded->config;
  cfg2.seed += 999;
  const auto meta2 = generate_trace(cfg2, loaded->sha256, root.path() / "s2");
  ASSERT_TRUE(meta2.has_value());
  EXPECT_NE(meta1->trace_sha256, meta2->trace_sha256);
}

TEST(Gen, AllSyntheticExamplesMatchGoUncompressedCsvSha256) {
  const std::string sha_path =
      std::string(TIERING_ALGO_FIXTURE_DIR) + "/go_synthetic_csv_sha256.txt";
  std::ifstream in(sha_path);
  ASSERT_TRUE(in.is_open()) << sha_path;

  std::size_t checked = 0;
  std::string line;
  while (std::getline(in, line)) {
    if (line.empty() || line[0] == '#') {
      continue;
    }
    std::istringstream ss(line);
    std::string filename;
    std::string expected_csv_sha;
    std::string go_gz_sha;
    ASSERT_TRUE(ss >> filename >> expected_csv_sha >> go_gz_sha) << line;
    SCOPED_TRACE(filename);

    const auto loaded = load_generator_config(example_path(filename));
    ASSERT_TRUE(loaded.has_value()) << loaded.error().message;

    TempDir dir("synth_" + filename);
    const auto meta = generate_trace(loaded->config, loaded->sha256, dir.path());
    ASSERT_TRUE(meta.has_value()) << meta.error().message;

    const auto actual_csv_sha = gunzip_sha256(dir.path() / "trace.csv.gz");
    ASSERT_TRUE(actual_csv_sha.has_value()) << actual_csv_sha.error().message;
    EXPECT_EQ(*actual_csv_sha, expected_csv_sha);
    ++checked;
  }
  EXPECT_EQ(checked, 4U);
}

TEST(Gen, PoissonMeanAndVarianceMatchLambda) {
  constexpr int kSamples = 200000;
  for (const double lam : {0.5, 5.0, 50.0, 500.0}) {
    GoRand rng(42, static_cast<std::uint64_t>(lam * 10.0));
    double sum = 0.0;
    double sum_sq = 0.0;
    for (int i = 0; i < kSamples; ++i) {
      const auto sample = sample_poisson(lam, rng);
      ASSERT_TRUE(sample.has_value()) << sample.error().message;
      const auto x = static_cast<double>(*sample);
      sum += x;
      sum_sq += x * x;
    }
    const double mean = sum / kSamples;
    const double var = (sum_sq - kSamples * mean * mean) / (kSamples - 1);
    EXPECT_LE(std::fabs(mean - lam) / lam, 0.02) << "lambda=" << lam;
    EXPECT_LE(std::fabs(var - lam) / lam, 0.02) << "lambda=" << lam;
  }
}

TEST(Gen, ZipfPopularitySlopeMatchesMinusOne) {
  GeneratorConfig cfg;
  cfg.schema = std::string(kSyntheticSchemaV3);
  cfg.seed = 12345;
  cfg.n_objects = 1000;
  cfg.n_days = 200;
  cfg.zipf_s = 1.0;
  cfg.total_reads_per_day = 5000.0;
  cfg.class_weights = {{"steady", 1.0}};
  cfg.burst = BurstConfig{.p_burst = 0.0, .burst_len_mean = 1.0, .burst_mult = 1.0};

  TempDir dir("zipf");
  const std::string sha(64, 'a');
  ASSERT_TRUE(generate_trace(cfg, sha, dir.path()).has_value());
  const auto tr = load_trace(dir.path() / "trace.csv.gz", 2000);
  ASSERT_TRUE(tr.has_value()) << tr.error().message;

  std::vector<double> reads;
  reads.reserve(tr->rows.size());
  for (const auto& row : tr->rows) {
    std::int64_t total = 0;
    for (std::size_t d = 0; d < row.counts.size(); ++d) {
      const auto c = static_cast<std::int64_t>(row.counts[d]);
      total += (d == 0) ? std::max<std::int64_t>(0, c - 1) : c;
    }
    reads.push_back(static_cast<double>(total));
  }
  std::sort(reads.begin(), reads.end(), std::greater<>());

  double sx = 0.0;
  double sy = 0.0;
  double sxy = 0.0;
  double sxx = 0.0;
  double n = 0.0;
  const std::size_t limit = std::min<std::size_t>(500, reads.size());
  for (std::size_t r = 1; r <= limit; ++r) {
    if (reads[r - 1] <= 0.0) {
      continue;
    }
    const double x = go_log(static_cast<double>(r));
    const double y = go_log(reads[r - 1]);
    sx += x;
    sy += y;
    sxy += x * y;
    sxx += x * x;
    n += 1.0;
  }
  const double slope = (n * sxy - sx * sy) / (n * sxx - sx * sx);
  EXPECT_GE(slope, -1.1);
  EXPECT_LE(slope, -0.9);
}

TEST(Gen, PeriodicClassRespectsPhaseWhenOffMultIsZero) {
  GeneratorConfig cfg;
  cfg.schema = std::string(kSyntheticSchemaV3);
  cfg.seed = 555;
  cfg.n_objects = 5;
  cfg.n_days = 30;
  cfg.zipf_s = 1.0;
  cfg.total_reads_per_day = 1000.0;
  cfg.class_weights = {{"periodic", 1.0}};
  cfg.periodic = PeriodicConfig{.periods = {7}, .peak_mult = 5.0, .off_mult = 0.0};
  cfg.burst = BurstConfig{.p_burst = 0.0, .burst_len_mean = 1.0, .burst_mult = 1.0};

  TempDir dir("periodic");
  ASSERT_TRUE(generate_trace(cfg, std::string(64, 'a'), dir.path()).has_value());
  const auto tr = load_trace(dir.path() / "trace.csv.gz", 10);
  ASSERT_TRUE(tr.has_value());

  for (const auto& row : tr->rows) {
    std::vector<std::int64_t> read_days;
    for (std::size_t d = 0; d < row.counts.size(); ++d) {
      const bool had_read = (d == 0) ? (row.counts[d] > 1U) : (row.counts[d] > 0U);
      if (had_read) {
        read_days.push_back(static_cast<std::int64_t>(d));
      }
    }
    if (read_days.empty()) {
      continue;
    }
    const std::int64_t phase = read_days[0] % 7;
    for (const std::int64_t d : read_days) {
      EXPECT_EQ(d % 7, phase) << row.id << " day " << d;
    }
  }
}

TEST(Gen, BurstMultipliesMeanReads) {
  GeneratorConfig base;
  base.schema = std::string(kSyntheticSchemaV3);
  base.seed = 777;
  base.n_objects = 200;
  base.n_days = 50;
  base.zipf_s = 1.0;
  base.total_reads_per_day = 2000.0;
  base.class_weights = {{"steady", 1.0}};
  base.burst = BurstConfig{.p_burst = 0.0, .burst_len_mean = 1.0, .burst_mult = 1.0};

  GeneratorConfig burst = base;
  burst.burst = BurstConfig{.p_burst = 1.0, .burst_len_mean = 100.0, .burst_mult = 10.0};

  TempDir root("burst");
  const std::string sha(64, 'a');
  ASSERT_TRUE(generate_trace(base, sha, root.path() / "no").has_value());
  ASSERT_TRUE(generate_trace(burst, sha, root.path() / "yes").has_value());

  auto count_reads = [](const std::filesystem::path& dir) {
    const auto tr = load_trace(dir / "trace.csv.gz", 500);
    EXPECT_TRUE(tr.has_value());
    std::int64_t total = 0;
    for (const auto& row : tr->rows) {
      for (std::size_t d = 0; d < row.counts.size(); ++d) {
        const auto c = static_cast<std::int64_t>(row.counts[d]);
        total += (d == 0) ? std::max<std::int64_t>(0, c - 1) : c;
      }
    }
    return total;
  };

  const double ratio = static_cast<double>(count_reads(root.path() / "yes")) /
                       static_cast<double>(count_reads(root.path() / "no"));
  EXPECT_GE(ratio, 9.0);
  EXPECT_LE(ratio, 11.0);
}

TEST(Gen, GeneratedTracePassesReaderInvariants) {
  const auto loaded = load_generator_config(example_path("tiny.json"));
  ASSERT_TRUE(loaded.has_value());

  TempDir dir("reader_invariants");
  ASSERT_TRUE(generate_trace(loaded->config, loaded->sha256, dir.path()).has_value());

  const auto tr = load_trace(dir.path() / "trace.csv.gz", 100);
  ASSERT_TRUE(tr.has_value()) << tr.error().message;
  ASSERT_EQ(static_cast<std::int64_t>(tr->rows.size()), loaded->config.n_objects);
  for (std::size_t i = 0; i < tr->rows.size(); ++i) {
    EXPECT_GE(tr->rows[i].counts[0], 1U);
    if (i > 0) {
      EXPECT_LT(tr->rows[i - 1].id, tr->rows[i].id);
    }
    const auto it = loaded->config.class_weights.find(tr->rows[i].label_class);
    ASSERT_NE(it, loaded->config.class_weights.end());
    EXPECT_GT(it->second, 0.0);
  }
}

TEST(Gen, ValidatesConfigAndReportsWriteFaults) {
  const nlohmann::json valid = nlohmann::json::parse(read_file_bytes(example_path("tiny.json")));
  auto expect_cfg_err = [&](const std::string& name, const nlohmann::json& doc) {
    SCOPED_TRACE(name);
    TempDir dir("cfg_" + name);
    const auto path = dir.path() / "config.json";
    write_file_bytes(path, doc.dump());
    EXPECT_FALSE(load_generator_config(path).has_value());
  };

  const std::vector<std::string> req_fields = {
      "schema",        "seed",  "n_objects", "n_days", "zipf_s", "total_reads_per_day",
      "class_weights", "burst",
  };
  for (const auto& f : req_fields) {
    auto missing = valid;
    missing.erase(f);
    expect_cfg_err("missing_" + f, missing);

    auto nulled = valid;
    nulled[f] = nullptr;
    expect_cfg_err("null_" + f, nulled);
  }

  for (const std::string k :
       {"start_day", "size", "delete", "noise", "create_op_weights", "p_overwrite", "day_seconds",
        "initial_storage_class", "preexisting_fraction"}) {
    auto extra = valid;
    extra[k] = 1;
    expect_cfg_err("removed_" + k, extra);
  }

  {
    auto active_missing = valid;
    active_missing["class_weights"] = {{"decay", 1.0}};
    active_missing.erase("decay");
    expect_cfg_err("active_decay_missing", active_missing);
  }
  {
    auto inactive_ok = valid;
    inactive_ok["class_weights"] = {{"steady", 1.0}};
    inactive_ok.erase("decay");
    inactive_ok.erase("write_once");
    inactive_ok.erase("periodic");
    TempDir dir("cfg_inactive_ok");
    const auto path = dir.path() / "config.json";
    write_file_bytes(path, inactive_ok.dump());
    const auto loaded = load_generator_config(path);
    ASSERT_TRUE(loaded.has_value()) << loaded.error().message;
    EXPECT_EQ(loaded->config.class_weights.at("steady"), 1.0);
  }
  {
    auto inactive_bad = valid;
    inactive_bad["class_weights"] = {{"steady", 1.0}};
    inactive_bad.erase("write_once");
    inactive_bad.erase("periodic");
    inactive_bad["decay"] = {{"wrong_key", 123}};
    expect_cfg_err("inactive_invalid_block", inactive_bad);
  }

  // Measure gzip write count on a multi-chunk config so write #1 (header/body) and the final
  // Z_FINISH write are distinct sink calls.
  GeneratorConfig multi_cfg;
  multi_cfg.schema = std::string(kSyntheticSchemaV3);
  multi_cfg.seed = 42;
  multi_cfg.n_objects = 2000;
  multi_cfg.n_days = 180;
  multi_cfg.zipf_s = 0.0;
  multi_cfg.total_reads_per_day = 200000.0;
  multi_cfg.class_weights = {{"steady", 1.0}};
  multi_cfg.burst = BurstConfig{.p_burst = 0.0, .burst_len_mean = 1.0, .burst_mult = 1.0};

  int gz_total_writes = 0;
  {
    TempDir dir("fault_baseline");
    FaultState base_state;
    const FileWriterOpener opener = [&](const std::filesystem::path& path) {
      return Result<std::unique_ptr<FileWriter>>(
          std::make_unique<DelegatingFaultWriter>(path, "trace.csv.gz", "", 0, base_state));
    };
    const auto res = generate_trace(multi_cfg, std::string(64, 'a'), dir.path(), opener);
    ASSERT_TRUE(res.has_value()) << res.error().message;
    gz_total_writes = base_state.write_calls;
  }
  ASSERT_GE(gz_total_writes, 2);

  struct FaultCase {
    const GeneratorConfig* cfg;
    std::string target_file;
    std::string stage;
    int write_ordinal;
  };
  const auto loaded = load_generator_config(example_path("tiny.json"));
  ASSERT_TRUE(loaded.has_value());
  const std::vector<FaultCase> cases = {
      {&multi_cfg, "trace.csv.gz", "write", 1},
      {&multi_cfg, "trace.csv.gz", "write", gz_total_writes},
      {&loaded->config, "trace.csv.gz", "flush", 0},
      {&loaded->config, "trace.csv.gz", "close", 0},
      {&loaded->config, "trace.meta.json", "write", 1},
      {&loaded->config, "trace.meta.json", "write", 2},
      {&loaded->config, "trace.meta.json", "flush", 0},
      {&loaded->config, "trace.meta.json", "close", 0},
  };

  for (const auto& fc : cases) {
    std::string label = fc.target_file;
    label.push_back(':');
    label.append(fc.stage);
    if (fc.write_ordinal > 0) {
      label.push_back('#');
      label.append(std::to_string(fc.write_ordinal));
    }
    SCOPED_TRACE(label);

    std::string tag = "fault_";
    tag.append(fc.target_file);
    tag.push_back('_');
    tag.append(fc.stage);
    tag.push_back('_');
    tag.append(std::to_string(fc.write_ordinal));
    TempDir dir(tag);

    FaultState state;
    const FileWriterOpener opener = [&](const std::filesystem::path& path) {
      return Result<std::unique_ptr<FileWriter>>(std::make_unique<DelegatingFaultWriter>(
          path, fc.target_file, fc.stage, fc.write_ordinal, state));
    };
    const auto res = generate_trace(*fc.cfg, loaded->sha256, dir.path(), opener);
    ASSERT_FALSE(res.has_value());

    std::string expected = "injected ";
    expected.append(fc.stage);
    if (fc.write_ordinal > 0) {
      expected.append(" #");
      expected.append(std::to_string(fc.write_ordinal));
    }
    expected.append(" error on ");
    expected.append(fc.target_file);
    EXPECT_NE(res.error().message.find(expected), std::string::npos)
        << "got: " << res.error().message << ", expected substring: " << expected;

    EXPECT_EQ(state.gz_opens, 1);
    EXPECT_EQ(state.meta_opens, fc.target_file == "trace.csv.gz" ? 0 : 1);
    if (fc.stage == "write") {
      EXPECT_EQ(state.write_calls, fc.write_ordinal);
      EXPECT_EQ(state.flush_calls, 0);
    } else if (fc.stage == "flush") {
      EXPECT_GT(state.write_calls, 0);
      EXPECT_EQ(state.flush_calls, 1);
    } else {
      EXPECT_GT(state.write_calls, 0);
      EXPECT_EQ(state.flush_calls, 1);
      EXPECT_EQ(state.close_calls, 1);
    }
  }
}

TEST(Dist, RejectsOutOfRangeSamplesWithoutOverflow) {
  GoRand rng(123, 456);
  const auto poisson_res = sample_poisson(1e30, rng);
  ASSERT_FALSE(poisson_res.has_value());
  EXPECT_EQ(poisson_res.error().kind, ErrorKind::kInvalid);

  const auto geo_res = sample_geometric(1e20, rng);
  ASSERT_FALSE(geo_res.has_value());
  EXPECT_EQ(geo_res.error().kind, ErrorKind::kInvalid);

  GeneratorConfig cfg;
  cfg.schema = std::string(kSyntheticSchemaV3);
  cfg.seed = 1;
  cfg.n_objects = 1;
  cfg.n_days = 1;
  cfg.zipf_s = 0.0;
  cfg.total_reads_per_day = 5e9;
  cfg.class_weights = {{"steady", 1.0}};
  cfg.burst = BurstConfig{.p_burst = 0.0, .burst_len_mean = 1.0, .burst_mult = 1.0};

  TempDir dir("uint32_limit");
  const auto u32_err = generate_trace(cfg, std::string(64, 'a'), dir.path());
  ASSERT_FALSE(u32_err.has_value());
  EXPECT_NE(u32_err.error().message.find("exceeds uint32 max"), std::string::npos)
      << u32_err.error().message;

  cfg.total_reads_per_day = 1e30;
  const auto i64_err = generate_trace(cfg, std::string(64, 'a'), dir.path());
  ASSERT_FALSE(i64_err.has_value());
  EXPECT_NE(i64_err.error().message.find("does not fit in int64"), std::string::npos)
      << i64_err.error().message;
}

TEST(Gen, HashesConfigFromSingleReadUsingFifo) {
  TempDir dir("fifo_cfg");
  const auto fifo_path = dir.path() / "config.json";
  ASSERT_EQ(mkfifo(fifo_path.c_str(), 0600), 0);

  const std::string config_bytes = read_file_bytes(example_path("tiny.json"));
  const auto expected_sha = bytes_sha256(config_bytes);
  ASSERT_TRUE(expected_sha.has_value());

  std::jthread writer([&] {
    std::ofstream out(fifo_path, std::ios::binary);
    out.write(config_bytes.data(), static_cast<std::streamsize>(config_bytes.size()));
    out.close();
  });

  const auto loaded = load_generator_config(fifo_path);
  writer.join();
  ASSERT_TRUE(loaded.has_value()) << loaded.error().message;
  EXPECT_EQ(loaded->sha256, *expected_sha);
}

}  // namespace
}  // namespace tiering::algo
