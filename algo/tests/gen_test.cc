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
#include <limits>
#include <map>
#include <memory>
#include <nlohmann/json.hpp>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "json_compare.h"
#include "temp_dir.h"
#include "tiering/algo/dist.h"
#include "tiering/algo/trace.h"
#include "tiering/error.h"

namespace tiering::algo {
namespace {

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

std::mt19937_64 make_test_rng(std::uint64_t seed, std::uint64_t stream) {
  std::seed_seq seq{
      static_cast<std::uint32_t>(seed),
      static_cast<std::uint32_t>(seed >> 32),
      static_cast<std::uint32_t>(stream),
      static_cast<std::uint32_t>(stream >> 32),
  };
  return std::mt19937_64(seq);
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

TEST(Gen, ObjectIsIndependentOfObjectCount) {
  const auto loaded = load_generator_config(example_path("tiny.json"));
  ASSERT_TRUE(loaded.has_value()) << loaded.error().message;

  TempDir root("obj_indep");

  // With identical seed and fixed per-object base rate (zipf_s = 0 and total scaled with
  // n_objects), every object present in both runs must match in class and daily counts.
  GeneratorConfig small = loaded->config;
  small.zipf_s = 0.0;
  small.n_objects = 10;
  small.total_reads_per_day = 500.0;
  GeneratorConfig large = small;
  large.n_objects = 25;
  large.total_reads_per_day = 1250.0;

  ASSERT_TRUE(generate_trace(small, loaded->sha256, root.path() / "small").has_value());
  ASSERT_TRUE(generate_trace(large, loaded->sha256, root.path() / "large").has_value());
  const auto tr_small = load_trace(root.path() / "small" / "trace.csv.gz", 100);
  const auto tr_large = load_trace(root.path() / "large" / "trace.csv.gz", 100);
  ASSERT_TRUE(tr_small.has_value()) << tr_small.error().message;
  ASSERT_TRUE(tr_large.has_value()) << tr_large.error().message;
  ASSERT_EQ(tr_small->rows.size(), 10U);
  ASSERT_EQ(tr_large->rows.size(), 25U);
  for (std::size_t i = 0; i < tr_small->rows.size(); ++i) {
    EXPECT_EQ(tr_large->rows[i].id, tr_small->rows[i].id);
    EXPECT_EQ(tr_large->rows[i].label_class, tr_small->rows[i].label_class);
    EXPECT_EQ(tr_large->rows[i].counts, tr_small->rows[i].counts);
  }

  // Even when n_objects changes the Zipf normalization and therefore base_i, each object's class
  // draw and periodic phase draw depend only on (seed, object index).
  GeneratorConfig p_small;
  p_small.schema = std::string(kSyntheticSchemaV3);
  p_small.seed = 2026;
  p_small.n_objects = 8;
  p_small.n_days = 28;
  p_small.zipf_s = 1.0;
  p_small.total_reads_per_day = 4000.0;
  p_small.class_weights = {{"periodic", 1.0}};
  p_small.periodic = PeriodicConfig{.periods = {7}, .peak_mult = 5.0, .off_mult = 0.0};
  p_small.burst = BurstConfig{.p_burst = 0.0, .burst_len_mean = 1.0, .burst_mult = 1.0};
  GeneratorConfig p_large = p_small;
  p_large.n_objects = 40;
  ASSERT_TRUE(generate_trace(p_small, loaded->sha256, root.path() / "p_small").has_value());
  ASSERT_TRUE(generate_trace(p_large, loaded->sha256, root.path() / "p_large").has_value());
  const auto tr_ps = load_trace(root.path() / "p_small" / "trace.csv.gz", 100);
  const auto tr_pl = load_trace(root.path() / "p_large" / "trace.csv.gz", 100);
  ASSERT_TRUE(tr_ps.has_value()) << tr_ps.error().message;
  ASSERT_TRUE(tr_pl.has_value()) << tr_pl.error().message;
  const auto first_read_day = [](const TraceRow& row) -> std::int64_t {
    for (std::size_t d = 0; d < row.counts.size(); ++d) {
      const bool active = (d == 0) ? (row.counts[d] > 1U) : (row.counts[d] > 0U);
      if (active) {
        return static_cast<std::int64_t>(d);
      }
    }
    return -1;
  };
  std::size_t compared_phases = 0;
  for (std::size_t i = 0; i < tr_ps->rows.size(); ++i) {
    EXPECT_EQ(tr_pl->rows[i].label_class, tr_ps->rows[i].label_class);
    const std::int64_t ds = first_read_day(tr_ps->rows[i]);
    const std::int64_t dl = first_read_day(tr_pl->rows[i]);
    if (ds >= 0 && dl >= 0) {
      EXPECT_EQ(dl % 7, ds % 7) << "obj " << i;
      ++compared_phases;
    }
  }
  EXPECT_GT(compared_phases, 0U);
}

TEST(Gen, TinyTraceCsvHashDetectsStdlibChanges) {
  // Change detector only for this C++ standard library (libstdc++ with std::mt19937_64);
  // it is not expected to match Go or a different standard library implementation.
  const auto loaded = load_generator_config(example_path("tiny.json"));
  ASSERT_TRUE(loaded.has_value()) << loaded.error().message;

  TempDir dir("tiny_hash");
  const auto meta = generate_trace(loaded->config, loaded->sha256, dir.path());
  ASSERT_TRUE(meta.has_value()) << meta.error().message;

  const auto csv_sha = gunzip_sha256(dir.path() / "trace.csv.gz");
  ASSERT_TRUE(csv_sha.has_value()) << csv_sha.error().message;
  EXPECT_EQ(*csv_sha, "00933a5c28bf89e6da6b1f1fbee81601acfef56da9eb50bf78f8738584887f48");
}

TEST(Gen, DiscreteClassWeightsMatchTargetProportions) {
  GeneratorConfig cfg;
  cfg.schema = std::string(kSyntheticSchemaV3);
  cfg.seed = 9001;
  cfg.n_objects = 20000;
  cfg.n_days = 1;
  cfg.zipf_s = 0.0;
  cfg.total_reads_per_day = 0.0;
  cfg.class_weights = {{"decay", 0.1}, {"periodic", 0.2}, {"steady", 0.3}, {"write_once", 0.4}};
  cfg.decay = DecayConfig{.tau_days = TauDistribution{.lognormal = {.mu = 1.0, .sigma = 0.0}}};
  cfg.write_once =
      WriteOnceConfig{.tau_days = TauDistribution{.lognormal = {.mu = 1.0, .sigma = 0.0}}};
  cfg.periodic = PeriodicConfig{.periods = {7}, .peak_mult = 1.0, .off_mult = 1.0};
  cfg.burst = BurstConfig{.p_burst = 0.0, .burst_len_mean = 1.0, .burst_mult = 1.0};

  TempDir dir("class_weights");
  ASSERT_TRUE(generate_trace(cfg, std::string(64, 'a'), dir.path()).has_value());
  const auto tr = load_trace(dir.path() / "trace.csv.gz", 25000);
  ASSERT_TRUE(tr.has_value()) << tr.error().message;

  std::map<std::string, std::int64_t> counts;
  for (const auto& row : tr->rows) {
    ++counts[row.label_class];
  }
  const double n = static_cast<double>(cfg.n_objects);
  for (const auto& [name, prob] : cfg.class_weights) {
    const double expected = n * prob;
    // 5 standard errors for Binomial(n, p) gives false-failure probability < 1e-6.
    const double tol = 5.0 * std::sqrt(n * prob * (1.0 - prob));
    EXPECT_LE(std::fabs(static_cast<double>(counts[name]) - expected), tol) << name;
  }
  // Check overflow-prone weights: compare complete traces against equivalent plain weights.
  {
    GeneratorConfig ov;
    ov.schema = std::string(kSyntheticSchemaV3);
    ov.seed = 42;
    ov.n_objects = 200;
    ov.n_days = 5;
    ov.zipf_s = 0.0;
    ov.total_reads_per_day = 200.0;
    ov.class_weights = {{"decay", 1e308}, {"steady", 1e308}, {"write_once", 0.0}};
    ov.decay = DecayConfig{.tau_days = TauDistribution{.lognormal = {.mu = 1.0, .sigma = 0.5}}};
    ov.burst = BurstConfig{.p_burst = 0.0, .burst_len_mean = 1.0, .burst_mult = 1.0};
    GeneratorConfig plain = ov;
    plain.class_weights = {{"decay", 1.0}, {"steady", 1.0}};
    TempDir ov_dir("weights_overflow");
    ASSERT_TRUE(generate_trace(ov, std::string(64, 'a'), ov_dir.path() / "ov").has_value());
    ASSERT_TRUE(generate_trace(plain, std::string(64, 'a'), ov_dir.path() / "plain").has_value());
    EXPECT_EQ(test_util::gunzip_bytes(ov_dir.path() / "ov" / "trace.csv.gz"),
              test_util::gunzip_bytes(ov_dir.path() / "plain" / "trace.csv.gz"));
    const auto ov_tr = load_trace(ov_dir.path() / "ov" / "trace.csv.gz", 500);
    ASSERT_TRUE(ov_tr.has_value()) << ov_tr.error().message;
    bool saw_decay = false;
    bool saw_steady = false;
    for (const auto& row : ov_tr->rows) {
      saw_decay = saw_decay || row.label_class == "decay";
      saw_steady = saw_steady || row.label_class == "steady";
    }
    EXPECT_TRUE(saw_decay);
    EXPECT_TRUE(saw_steady);
  }
  {
    GeneratorConfig zero_p;
    zero_p.schema = std::string(kSyntheticSchemaV3);
    zero_p.seed = 42;
    zero_p.n_objects = 200;
    zero_p.n_days = 5;
    zero_p.zipf_s = 0.0;
    zero_p.total_reads_per_day = 200.0;
    zero_p.class_weights = {{"periodic", 0.0}, {"steady", 1.0}};
    zero_p.burst = BurstConfig{.p_burst = 0.0, .burst_len_mean = 1.0, .burst_mult = 1.0};
    GeneratorConfig plain = zero_p;
    plain.class_weights = {{"steady", 1.0}};
    TempDir zp_dir("weights_zero_periodic");
    ASSERT_TRUE(generate_trace(zero_p, std::string(64, 'a'), zp_dir.path() / "zp").has_value());
    ASSERT_TRUE(generate_trace(plain, std::string(64, 'a'), zp_dir.path() / "plain").has_value());
    EXPECT_EQ(test_util::gunzip_bytes(zp_dir.path() / "zp" / "trace.csv.gz"),
              test_util::gunzip_bytes(zp_dir.path() / "plain" / "trace.csv.gz"));
  }
}

TEST(Gen, DistributionsMatchTheoreticalMeanAndVariance) {
  constexpr int kSamples = 200000;
  constexpr double kN = static_cast<double>(kSamples);

  // Poisson(lam): var = lam, mu4 - var^2 = lam + 2 * lam^2. 5 SE bound (p < 1e-6).
  for (const double lam : {0.5, 5.0, 50.0, 500.0}) {
    auto rng = make_test_rng(42, static_cast<std::uint64_t>(lam * 10.0));
    double sum = 0.0;
    double sum_sq = 0.0;
    for (int i = 0; i < kSamples; ++i) {
      const auto sample = sample_poisson(lam, rng);
      ASSERT_TRUE(sample.has_value()) << sample.error().message;
      const auto x = static_cast<double>(*sample);
      sum += x;
      sum_sq += x * x;
    }
    const double mean = sum / kN;
    const double var = (sum_sq - kN * mean * mean) / (kN - 1.0);
    EXPECT_LE(std::fabs(mean - lam), 5.0 * std::sqrt(lam / kN)) << "poisson mean lam=" << lam;
    EXPECT_LE(std::fabs(var - lam), 5.0 * std::sqrt((lam + 2.0 * lam * lam) / kN))
        << "poisson var lam=" << lam;
  }

  // Geometric(mean=m, support {1,2,...}): p = 1/m, q = 1-p, var = q/p^2,
  // mu4 - var^2 = var^2 * (8 + p^2 / q). 5 SE bound.
  for (const double gm : {1.5, 3.0, 10.0}) {
    auto rng = make_test_rng(43, static_cast<std::uint64_t>(gm * 10.0));
    double sum = 0.0;
    double sum_sq = 0.0;
    for (int i = 0; i < kSamples; ++i) {
      const auto sample = sample_geometric(gm, rng);
      ASSERT_TRUE(sample.has_value()) << sample.error().message;
      const auto x = static_cast<double>(*sample);
      sum += x;
      sum_sq += x * x;
    }
    const double p = 1.0 / gm;
    const double q = 1.0 - p;
    const double want_var = q / (p * p);
    const double mu4_minus_v2 = want_var * want_var * (8.0 + (p * p) / q);
    const double mean = sum / kN;
    const double var = (sum_sq - kN * mean * mean) / (kN - 1.0);
    EXPECT_LE(std::fabs(mean - gm), 5.0 * std::sqrt(want_var / kN)) << "geom mean=" << gm;
    EXPECT_LE(std::fabs(var - want_var), 5.0 * std::sqrt(mu4_minus_v2 / kN)) << "geom var=" << gm;
  }

  // Lognormal(mu, sigma): raw moments E[X^k] = exp(k*mu + k^2*sigma^2/2). 5 SE bound.
  for (const auto& [mu, sigma] : std::vector<std::pair<double, double>>{{0.5, 0.3}, {-0.5, 0.5}}) {
    auto rng = make_test_rng(44, std::bit_cast<std::uint64_t>(mu));
    double sum = 0.0;
    double sum_sq = 0.0;
    for (int i = 0; i < kSamples; ++i) {
      const double x = sample_lognormal(mu, sigma, rng);
      sum += x;
      sum_sq += x * x;
    }
    const double m1 = std::exp(mu + 0.5 * sigma * sigma);
    const double m2 = std::exp(2.0 * mu + 2.0 * sigma * sigma);
    const double m3 = std::exp(3.0 * mu + 4.5 * sigma * sigma);
    const double m4 = std::exp(4.0 * mu + 8.0 * sigma * sigma);
    const double want_var = m2 - m1 * m1;
    const double mu4 = m4 - 4.0 * m1 * m3 + 6.0 * m1 * m1 * m2 - 3.0 * m1 * m1 * m1 * m1;
    const double mean = sum / kN;
    const double var = (sum_sq - kN * mean * mean) / (kN - 1.0);
    EXPECT_LE(std::fabs(mean - m1), 5.0 * std::sqrt(want_var / kN)) << "lognormal mean";
    EXPECT_LE(std::fabs(var - want_var), 5.0 * std::sqrt((mu4 - want_var * want_var) / kN))
        << "lognormal var";
  }

  // Pareto(xm, alpha) with lighter tails (alpha >= 10) reduces outlier risk on the 5-SE variance
  // check under another standard library; it does not eliminate it.
  for (const auto& [xm, alpha] : std::vector<std::pair<double, double>>{{2.0, 10.0}, {1.0, 12.0}}) {
    auto rng = make_test_rng(45, std::bit_cast<std::uint64_t>(alpha));
    double sum = 0.0;
    double sum_sq = 0.0;
    for (int i = 0; i < kSamples; ++i) {
      const double x = sample_pareto(xm, alpha, rng);
      sum += x;
      sum_sq += x * x;
    }
    const double m1 = alpha * xm / (alpha - 1.0);
    const double m2 = alpha * xm * xm / (alpha - 2.0);
    const double m3 = alpha * std::pow(xm, 3.0) / (alpha - 3.0);
    const double m4 = alpha * std::pow(xm, 4.0) / (alpha - 4.0);
    const double want_var = m2 - m1 * m1;
    const double mu4 = m4 - 4.0 * m1 * m3 + 6.0 * m1 * m1 * m2 - 3.0 * m1 * m1 * m1 * m1;
    const double mean = sum / kN;
    const double var = (sum_sq - kN * mean * mean) / (kN - 1.0);
    EXPECT_LE(std::fabs(mean - m1), 5.0 * std::sqrt(want_var / kN)) << "pareto mean";
    EXPECT_LE(std::fabs(var - want_var), 5.0 * std::sqrt((mu4 - want_var * want_var) / kN))
        << "pareto var";
  }

  // Lognormal with sigma == 0 returns exact exp(mu).
  auto rng0 = make_test_rng(46, 0);
  EXPECT_EQ(sample_lognormal(1.25, 0.0, rng0), std::exp(1.25));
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
    const double x = std::log(static_cast<double>(r));
    const double y = std::log(reads[r - 1]);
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
  for (const std::string name :
       {"tiny.json", "archive-heavy.json", "mixed.json", "periodic-heavy.json"}) {
    SCOPED_TRACE(name);
    const auto loaded = load_generator_config(example_path(name));
    ASSERT_TRUE(loaded.has_value()) << loaded.error().message;

    TempDir dir("reader_invariants_" + name);
    ASSERT_TRUE(generate_trace(loaded->config, loaded->sha256, dir.path()).has_value());

    const auto tr = load_trace(dir.path() / "trace.csv.gz", loaded->config.n_objects);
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
  auto rng = make_test_rng(123, 456);
  EXPECT_EQ(sample_poisson(0.0, rng).value(), 0);
  EXPECT_EQ(sample_poisson(-1.0, rng).value(), 0);
  EXPECT_FALSE(sample_poisson(std::numeric_limits<double>::quiet_NaN(), rng).has_value());
  EXPECT_FALSE(sample_poisson(std::numeric_limits<double>::infinity(), rng).has_value());
  EXPECT_FALSE(sample_poisson(4294967296.0, rng).has_value());

  const auto poisson_res = sample_poisson(1e30, rng);
  ASSERT_FALSE(poisson_res.has_value());
  EXPECT_EQ(poisson_res.error().kind, ErrorKind::kInvalid);

  EXPECT_EQ(sample_geometric(0.5, rng).value(), 1);
  EXPECT_EQ(sample_geometric(1.0, rng).value(), 1);
  EXPECT_FALSE(sample_geometric(std::numeric_limits<double>::quiet_NaN(), rng).has_value());
  EXPECT_FALSE(sample_geometric(std::numeric_limits<double>::infinity(), rng).has_value());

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
