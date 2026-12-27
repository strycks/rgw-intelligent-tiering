// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/algo/gen.h"

#include <zconf.h>
#include <zlib.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <filesystem>
#include <fstream>
#include <ios>
#include <limits>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "artifact_codec.h"
#include "tiering/algo/dist.h"
#include "tiering/algo/trace.h"
#include "tiering/error.h"
#include "tiering/file_io.h"
#include "tiering/go_json.h"
#include "tiering/strict_json.h"

namespace tiering::algo {
namespace {

constexpr std::int64_t kMaxObjects = 10000000;
constexpr std::uint64_t kMaxUint32 = std::numeric_limits<std::uint32_t>::max();
constexpr std::size_t kDeflateChunkBytes = std::size_t{64} * 1024U;

void close_preserving_error(FileWriter& writer) {
  if (auto res = writer.close(); !res) {
    // Keep the earlier failure that caused this cleanup path.
  }
}

bool is_finite_non_neg(double v) noexcept { return std::isfinite(v) && v >= 0.0; }

bool is_allowed_class(std::string_view name) noexcept {
  return name == "decay" || name == "steady" || name == "periodic" || name == "write_once";
}

double class_weight(const GeneratorConfig& cfg, const std::string& name) noexcept {
  const auto it = cfg.class_weights.find(name);
  return it == cfg.class_weights.end() ? 0.0 : it->second;
}

Result<TauDistribution> parse_tau_block(const nlohmann::json& obj, const std::string& path) {
  nlohmann::json tau_days;
  JsonFields root(obj, path);
  root.required("tau_days", tau_days);
  if (auto ok = root.finish(); !ok) {
    return std::unexpected(ok.error());
  }

  nlohmann::json lognormal;
  JsonFields td(tau_days, path + ".tau_days");
  td.required("lognormal", lognormal);
  if (auto ok = td.finish(); !ok) {
    return std::unexpected(ok.error());
  }

  TauDistribution out;
  JsonFields ln(lognormal, path + ".tau_days.lognormal");
  ln.required("mu", out.lognormal.mu).required("sigma", out.lognormal.sigma);
  if (auto ok = ln.finish(); !ok) {
    return std::unexpected(ok.error());
  }
  return out;
}

Result<PeriodicConfig> parse_periodic_block(const nlohmann::json& obj) {
  PeriodicConfig out;
  JsonFields fields(obj, "periodic");
  fields.required("periods", out.periods)
      .required("peak_mult", out.peak_mult)
      .required("off_mult", out.off_mult);
  if (auto ok = fields.finish(); !ok) {
    return std::unexpected(ok.error());
  }
  return out;
}

Result<BurstConfig> parse_burst_block(const nlohmann::json& obj) {
  BurstConfig out;
  JsonFields fields(obj, "burst");
  fields.required("p_burst", out.p_burst)
      .required("burst_len_mean", out.burst_len_mean)
      .required("burst_mult", out.burst_mult);
  if (auto ok = fields.finish(); !ok) {
    return std::unexpected(ok.error());
  }
  return out;
}

class OsFileWriter final : public FileWriter {
 public:
  explicit OsFileWriter(const std::filesystem::path& path)
      : path_(path), stream_(path, std::ios::binary | std::ios::trunc) {}

  bool is_open() const noexcept { return stream_.is_open(); }

  Result<void> write(std::string_view data) override {
    if (!stream_.is_open()) {
      return fail(ErrorKind::kPermanent, "file not open: " + path_.filename().string(), EBADF);
    }
    stream_.write(data.data(), static_cast<std::streamsize>(data.size()));
    if (!stream_.good()) {
      return fail(ErrorKind::kTransient, "write failed: " + path_.filename().string(), errno);
    }
    return {};
  }

  Result<void> flush() override {
    if (!stream_.is_open()) {
      return {};
    }
    stream_.flush();
    if (!stream_.good()) {
      return fail(ErrorKind::kTransient, "flush failed: " + path_.filename().string(), errno);
    }
    return {};
  }

  Result<void> close() override {
    if (!stream_.is_open()) {
      return {};
    }
    stream_.flush();
    const bool flush_ok = stream_.good();
    stream_.close();
    if (!flush_ok || stream_.fail()) {
      return fail(ErrorKind::kTransient, "close failed: " + path_.filename().string(), errno);
    }
    return {};
  }

 private:
  std::filesystem::path path_;
  std::ofstream stream_;
};

Result<std::unique_ptr<FileWriter>> default_open_writer(const std::filesystem::path& path) {
  auto writer = std::make_unique<OsFileWriter>(path);
  if (!writer->is_open()) {
    return fail(ErrorKind::kPermanent, "create " + path.filename().string() + " failed", errno);
  }
  return std::unique_ptr<FileWriter>(std::move(writer));
}

class GzipStream {
 public:
  GzipStream(FileWriter& sink, std::string filename)
      : sink_(sink), filename_(std::move(filename)) {}

  GzipStream(const GzipStream&) = delete;
  GzipStream& operator=(const GzipStream&) = delete;
  GzipStream(GzipStream&&) = delete;
  GzipStream& operator=(GzipStream&&) = delete;

  ~GzipStream() {
    if (init_) {
      deflateEnd(&zs_);
    }
  }

  Result<void> init() {
    zs_ = {};
    const int rc = deflateInit2(&zs_, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 16 + MAX_WBITS, 8,
                                Z_DEFAULT_STRATEGY);
    if (rc != Z_OK) {
      return fail(ErrorKind::kPermanent, "init gzip " + filename_ + ": deflateInit2 failed");
    }
    init_ = true;
    hdr_ = {};
    hdr_.os = 255;  // deterministic header: no time, no name, OS unknown
    if (deflateSetHeader(&zs_, &hdr_) != Z_OK) {
      return fail(ErrorKind::kPermanent, "init gzip " + filename_ + ": deflateSetHeader failed");
    }
    return {};
  }

  Result<void> write(std::string_view data) {
    zs_.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(data.data()));
    zs_.avail_in = static_cast<uInt>(data.size());
    while (zs_.avail_in > 0) {
      zs_.next_out = reinterpret_cast<Bytef*>(out_buf_.data());
      zs_.avail_out = static_cast<uInt>(out_buf_.size());
      const int rc = deflate(&zs_, Z_NO_FLUSH);
      if (rc != Z_OK) {
        return fail(ErrorKind::kPermanent, "write " + filename_ + ": deflate failed");
      }
      const std::size_t produced = out_buf_.size() - zs_.avail_out;
      if (produced > 0) {
        if (auto res = sink_.write(std::string_view(out_buf_.data(), produced)); !res) {
          return fail(res.error().kind, "write " + filename_ + ": " + res.error().message,
                      res.error().code);
        }
      }
    }
    return {};
  }

  Result<void> finish() {
    if (!init_) {
      return {};
    }
    zs_.next_in = Z_NULL;
    zs_.avail_in = 0;
    int rc = Z_OK;
    do {
      zs_.next_out = reinterpret_cast<Bytef*>(out_buf_.data());
      zs_.avail_out = static_cast<uInt>(out_buf_.size());
      rc = deflate(&zs_, Z_FINISH);
      if (rc != Z_OK && rc != Z_STREAM_END) {
        return fail(ErrorKind::kPermanent, "close " + filename_ + ": deflate finish failed");
      }
      const std::size_t produced = out_buf_.size() - zs_.avail_out;
      if (produced > 0) {
        if (auto res = sink_.write(std::string_view(out_buf_.data(), produced)); !res) {
          return fail(res.error().kind, "close " + filename_ + ": " + res.error().message,
                      res.error().code);
        }
      }
    } while (rc != Z_STREAM_END);
    deflateEnd(&zs_);
    init_ = false;
    return {};
  }

 private:
  FileWriter& sink_;
  std::string filename_;
  z_stream zs_{};
  gz_header hdr_{};
  bool init_ = false;
  std::array<char, kDeflateChunkBytes> out_buf_{};
};

std::string format_object_id(std::int64_t index) {
  std::array<char, 32> buf{};
  const int n = std::snprintf(buf.data(), buf.size(), "obj_%07lld", static_cast<long long>(index));
  return std::string(buf.data(), static_cast<std::size_t>(n));
}

Result<void> write_meta_file(const std::filesystem::path& meta_path, const TraceMeta& meta,
                             const FileWriterOpener& open_fn) {
  GoJson::Object obj;
  obj.emplace_back("schema", meta.schema);
  obj.emplace_back("source", meta.source);
  obj.emplace_back("n_days", meta.n_days);
  obj.emplace_back("n_objects", meta.n_objects);
  obj.emplace_back("trace_sha256", meta.trace_sha256);
  if (meta.generator_config_sha256 && !meta.generator_config_sha256->empty()) {
    obj.emplace_back("generator_config_sha256", *meta.generator_config_sha256);
  }
  if (meta.seed) {
    obj.emplace_back("seed", *meta.seed);
  }
  auto meta_json = go_json_dump(GoJson::object(std::move(obj)), true);
  if (!meta_json) {
    return fail(meta_json.error().kind, "marshal meta: " + meta_json.error().message,
                meta_json.error().code);
  }

  const std::string name = meta_path.filename().string();
  auto writer_res = open_fn(meta_path);
  if (!writer_res) {
    return fail(writer_res.error().kind, "create " + name + ": " + writer_res.error().message,
                writer_res.error().code);
  }
  auto& writer = **writer_res;

  if (auto res = writer.write(*meta_json); !res) {
    close_preserving_error(writer);
    return fail(res.error().kind, "write " + name + ": " + res.error().message, res.error().code);
  }
  if (auto res = writer.write("\n"); !res) {
    close_preserving_error(writer);
    return fail(res.error().kind, "write " + name + ": " + res.error().message, res.error().code);
  }
  if (auto res = writer.flush(); !res) {
    close_preserving_error(writer);
    return fail(res.error().kind, "flush " + name + ": " + res.error().message, res.error().code);
  }
  if (auto res = writer.close(); !res) {
    return fail(res.error().kind, "close " + name + ": " + res.error().message, res.error().code);
  }
  return {};
}

}  // namespace

Result<void> validate_generator_config(const GeneratorConfig& cfg) {
  if (cfg.schema != kSyntheticSchemaV3) {
    return fail(ErrorKind::kInvalid, "invalid schema \"" + cfg.schema + "\", expected \"" +
                                         std::string(kSyntheticSchemaV3) + "\"");
  }
  if (cfg.n_objects < 1 || cfg.n_objects > kMaxObjects) {
    return fail(ErrorKind::kInvalid,
                "n_objects must be in [1, 10000000], got " + std::to_string(cfg.n_objects));
  }
  if (cfg.n_days < 1 || cfg.n_days > kMaxTraceDays) {
    return fail(ErrorKind::kInvalid,
                "n_days must be in [1, 100000], got " + std::to_string(cfg.n_days));
  }
  if (!is_finite_non_neg(cfg.zipf_s)) {
    return fail(ErrorKind::kInvalid, "zipf_s must be finite and >= 0");
  }
  if (!is_finite_non_neg(cfg.total_reads_per_day)) {
    return fail(ErrorKind::kInvalid, "total_reads_per_day must be finite and >= 0");
  }
  if (cfg.class_weights.empty()) {
    return fail(ErrorKind::kInvalid, "class_weights cannot be empty");
  }
  double class_sum = 0.0;
  for (const auto& [name, weight] : cfg.class_weights) {
    if (!is_allowed_class(name)) {
      return fail(ErrorKind::kInvalid, "unknown class_weights key \"" + name + "\"");
    }
    if (!is_finite_non_neg(weight)) {
      return fail(ErrorKind::kInvalid, "class_weights[" + name + "] must be finite >= 0");
    }
    class_sum += weight;
  }
  if (class_sum <= 0.0) {
    return fail(ErrorKind::kInvalid, "class_weights total sum must be > 0");
  }

  if (class_weight(cfg, "decay") > 0.0 && !cfg.decay) {
    return fail(ErrorKind::kInvalid, "decay block required when class_weights.decay > 0");
  }
  if (cfg.decay) {
    if (!std::isfinite(cfg.decay->tau_days.lognormal.mu)) {
      return fail(ErrorKind::kInvalid, "decay.tau_days.lognormal.mu must be finite");
    }
    if (!is_finite_non_neg(cfg.decay->tau_days.lognormal.sigma)) {
      return fail(ErrorKind::kInvalid, "decay.tau_days.lognormal.sigma must be finite and >= 0");
    }
  }

  if (class_weight(cfg, "write_once") > 0.0 && !cfg.write_once) {
    return fail(ErrorKind::kInvalid, "write_once block required when class_weights.write_once > 0");
  }
  if (cfg.write_once) {
    if (!std::isfinite(cfg.write_once->tau_days.lognormal.mu)) {
      return fail(ErrorKind::kInvalid, "write_once.tau_days.lognormal.mu must be finite");
    }
    if (!is_finite_non_neg(cfg.write_once->tau_days.lognormal.sigma)) {
      return fail(ErrorKind::kInvalid,
                  "write_once.tau_days.lognormal.sigma must be finite and >= 0");
    }
  }

  if (class_weight(cfg, "periodic") > 0.0 && !cfg.periodic) {
    return fail(ErrorKind::kInvalid, "periodic block required when class_weights.periodic > 0");
  }
  if (cfg.periodic) {
    if (cfg.periodic->periods.empty()) {
      return fail(ErrorKind::kInvalid, "periodic.periods cannot be empty");
    }
    for (const std::int64_t p : cfg.periodic->periods) {
      if (p < 1) {
        return fail(ErrorKind::kInvalid,
                    "periodic.periods must all be >= 1, got " + std::to_string(p));
      }
    }
    if (!is_finite_non_neg(cfg.periodic->peak_mult)) {
      return fail(ErrorKind::kInvalid, "periodic.peak_mult must be finite and >= 0");
    }
    if (!is_finite_non_neg(cfg.periodic->off_mult)) {
      return fail(ErrorKind::kInvalid, "periodic.off_mult must be finite and >= 0");
    }
  }

  if (!std::isfinite(cfg.burst.p_burst) || cfg.burst.p_burst < 0.0 || cfg.burst.p_burst > 1.0) {
    return fail(ErrorKind::kInvalid, "burst.p_burst must be in [0, 1]");
  }
  if (!std::isfinite(cfg.burst.burst_len_mean) || cfg.burst.burst_len_mean < 1.0) {
    return fail(ErrorKind::kInvalid, "burst.burst_len_mean must be >= 1");
  }
  if (!is_finite_non_neg(cfg.burst.burst_mult)) {
    return fail(ErrorKind::kInvalid, "burst.burst_mult must be finite and >= 0");
  }
  return {};
}

Result<LoadedGeneratorConfig> load_generator_config(const std::filesystem::path& path) {
  auto content_res = read_file(path);
  if (!content_res) {
    return fail(content_res.error().kind,
                "read generator config " + path.string() + ": " + content_res.error().message,
                content_res.error().code);
  }
  const std::string& content = *content_res;

  auto sha_res = bytes_sha256(content);
  if (!sha_res) {
    return std::unexpected(sha_res.error());
  }

  auto parsed = parse_strict_json(content);
  if (!parsed) {
    return fail(ErrorKind::kInvalid, "parse generator config: " + parsed.error().message);
  }

  GeneratorConfig cfg;
  std::optional<nlohmann::json> decay_obj;
  std::optional<nlohmann::json> periodic_obj;
  std::optional<nlohmann::json> write_once_obj;
  nlohmann::json burst_obj;

  JsonFields fields(*parsed);
  fields.required("schema", cfg.schema)
      .optional("note", cfg.note)
      .required("seed", cfg.seed)
      .required("n_objects", cfg.n_objects)
      .required("n_days", cfg.n_days)
      .required("zipf_s", cfg.zipf_s)
      .required("total_reads_per_day", cfg.total_reads_per_day)
      .required("class_weights", cfg.class_weights)
      .optional("decay", decay_obj)
      .optional("periodic", periodic_obj)
      .optional("write_once", write_once_obj)
      .required("burst", burst_obj);
  if (auto ok = fields.finish(); !ok) {
    return std::unexpected(ok.error());
  }

  if (decay_obj) {
    auto res = parse_tau_block(*decay_obj, "decay");
    if (!res) {
      return std::unexpected(res.error());
    }
    cfg.decay = DecayConfig{.tau_days = *res};
  }
  if (write_once_obj) {
    auto res = parse_tau_block(*write_once_obj, "write_once");
    if (!res) {
      return std::unexpected(res.error());
    }
    cfg.write_once = WriteOnceConfig{.tau_days = *res};
  }
  if (periodic_obj) {
    auto res = parse_periodic_block(*periodic_obj);
    if (!res) {
      return std::unexpected(res.error());
    }
    cfg.periodic = std::move(*res);
  }
  {
    auto res = parse_burst_block(burst_obj);
    if (!res) {
      return std::unexpected(res.error());
    }
    cfg.burst = *res;
  }

  if (auto ok = validate_generator_config(cfg); !ok) {
    return std::unexpected(ok.error());
  }
  return LoadedGeneratorConfig{.config = std::move(cfg), .sha256 = std::move(*sha_res)};
}

Result<TraceMeta> generate_trace(const GeneratorConfig& cfg, std::string_view cfg_sha256,
                                 const std::filesystem::path& out_dir,
                                 const FileWriterOpener& opener) {
  if (auto ok = validate_generator_config(cfg); !ok) {
    return std::unexpected(ok.error());
  }
  if (auto ok = artifact_detail::mkdir_all(out_dir); !ok) {
    return fail(ErrorKind::kPermanent,
                "create outDir " + out_dir.string() + ": " + ok.error().message, ok.error().code);
  }

  const FileWriterOpener open_fn = opener ? opener : FileWriterOpener(default_open_writer);

  // Compute Zipf normalization in O(1) memory using the exact same summation order as Go.
  double norm_const = 0.0;
  for (std::int64_t i = 1; i <= cfg.n_objects; ++i) {
    norm_const += 1.0 / std::pow(static_cast<double>(i), cfg.zipf_s);
  }

  // Omit zero-weight classes so discrete_distribution can never select one (for example on an
  // exact 0.0 draw). Rescale positive weights by the largest one so the sum cannot overflow for
  // weights near DBL_MAX, then drop any weight that underflows to 0.0 after rescaling.
  double max_weight = 0.0;
  for (const auto& [name, weight] : cfg.class_weights) {
    if (weight > 0.0) {
      max_weight = std::max(max_weight, weight);
    }
  }
  std::vector<std::string> class_names;
  std::vector<double> class_weights;
  class_names.reserve(cfg.class_weights.size());
  class_weights.reserve(cfg.class_weights.size());
  for (const auto& [name, weight] : cfg.class_weights) {
    const double scaled = weight / max_weight;
    if (scaled > 0.0) {
      class_names.push_back(name);
      class_weights.push_back(scaled);
    }
  }
  std::discrete_distribution<std::size_t> class_dist(class_weights.begin(), class_weights.end());
  std::uniform_real_distribution<double> unit_dist(0.0, 1.0);

  const auto gz_path = out_dir / "trace.csv.gz";
  const std::string gz_name = gz_path.filename().string();
  auto gz_writer_res = open_fn(gz_path);
  if (!gz_writer_res) {
    return fail(gz_writer_res.error().kind,
                "create " + gz_name + ": " + gz_writer_res.error().message,
                gz_writer_res.error().code);
  }
  auto& gz_writer = **gz_writer_res;

  GzipStream gzip(gz_writer, gz_name);
  if (auto res = gzip.init(); !res) {
    close_preserving_error(gz_writer);
    return std::unexpected(res.error());
  }

  std::string row_buf;
  row_buf.reserve(static_cast<std::size_t>(cfg.n_days) * 4U + 64U);
  row_buf = "object_id,class";
  for (std::int64_t d = 0; d < cfg.n_days; ++d) {
    row_buf.append(",y_");
    row_buf.append(std::to_string(d));
  }
  row_buf.push_back('\n');
  if (auto res = gzip.write(row_buf); !res) {
    close_preserving_error(gz_writer);
    return std::unexpected(res.error());
  }

  // Generation stays single-threaded because libstdc++'s std::poisson_distribution calls lgamma,
  // which writes the global signgam. Each object gets its own generator seeded from (seed, index)
  // so its draws do not depend on the other objects.
  for (std::int64_t i = 0; i < cfg.n_objects; ++i) {
    const std::string obj_id = format_object_id(i);
    const auto seed_u = static_cast<std::uint64_t>(cfg.seed);
    const auto idx_u = static_cast<std::uint64_t>(i);
    std::seed_seq seq{
        static_cast<std::uint32_t>(seed_u),
        static_cast<std::uint32_t>(seed_u >> 32),
        static_cast<std::uint32_t>(idx_u),
        static_cast<std::uint32_t>(idx_u >> 32),
    };
    std::mt19937_64 rng(seq);
    const double p_i = (1.0 / std::pow(static_cast<double>(i + 1), cfg.zipf_s)) / norm_const;
    const double base_i = cfg.total_reads_per_day * p_i;
    const std::string& class_name = class_names[class_dist(rng)];

    double tau = 0.0;
    if (class_name == "decay" && cfg.decay.has_value()) {
      const auto& ln = cfg.decay->tau_days.lognormal;
      tau = sample_lognormal(ln.mu, ln.sigma, rng);
    } else if (class_name == "write_once" && cfg.write_once.has_value()) {
      const auto& ln = cfg.write_once->tau_days.lognormal;
      tau = sample_lognormal(ln.mu, ln.sigma, rng);
    }

    std::int64_t period = 0;
    std::int64_t phase = 0;
    double peak_mult = 1.0;
    double off_mult = 1.0;
    if (class_name == "periodic" && cfg.periodic.has_value()) {
      const auto& pcfg = *cfg.periodic;
      std::uniform_int_distribution<std::size_t> period_dist(0, pcfg.periods.size() - 1);
      period = pcfg.periods[period_dist(rng)];
      std::uniform_int_distribution<std::int64_t> phase_dist(0, period - 1);
      phase = phase_dist(rng);
      peak_mult = pcfg.peak_mult;
      off_mult = pcfg.off_mult;
    }

    row_buf.clear();
    row_buf.append(obj_id);
    row_buf.push_back(',');
    row_buf.append(class_name);

    std::int64_t burst_remaining = 0;
    for (std::int64_t d = 0; d < cfg.n_days; ++d) {
      if (burst_remaining <= 0) {
        if (cfg.burst.p_burst > 0.0 && unit_dist(rng) < cfg.burst.p_burst) {
          auto burst_res = sample_geometric(cfg.burst.burst_len_mean, rng);
          if (!burst_res) {
            close_preserving_error(gz_writer);
            return std::unexpected(burst_res.error());
          }
          burst_remaining = *burst_res;
        }
      }

      double burst_mult = 1.0;
      if (burst_remaining > 0) {
        burst_mult = cfg.burst.burst_mult;
        --burst_remaining;
      }

      double shape = 1.0;
      if (class_name == "decay" || class_name == "write_once") {
        if (tau > 0.0) {
          shape = std::exp(-static_cast<double>(d) / tau);
        }
      } else if (class_name == "periodic") {
        shape = ((d - phase) % period == 0) ? peak_mult : off_mult;
      }

      const double lam = base_i * shape * burst_mult;
      auto reads_res = sample_poisson(lam, rng);
      if (!reads_res) {
        close_preserving_error(gz_writer);
        return std::unexpected(reads_res.error());
      }
      const std::uint64_t put = (d == 0) ? 1ULL : 0ULL;
      const std::uint64_t y_d = static_cast<std::uint64_t>(*reads_res) + put;
      if (y_d > kMaxUint32) {
        close_preserving_error(gz_writer);
        return fail(ErrorKind::kInvalid, "daily count " + std::to_string(y_d) + " on day " +
                                             std::to_string(d) + " exceeds uint32 max");
      }
      row_buf.push_back(',');
      row_buf.append(std::to_string(y_d));
    }
    row_buf.push_back('\n');
    if (auto res = gzip.write(row_buf); !res) {
      close_preserving_error(gz_writer);
      return std::unexpected(res.error());
    }
  }

  if (auto res = gzip.finish(); !res) {
    close_preserving_error(gz_writer);
    return std::unexpected(res.error());
  }
  if (auto res = gz_writer.flush(); !res) {
    close_preserving_error(gz_writer);
    return fail(res.error().kind, "flush " + gz_name + ": " + res.error().message,
                res.error().code);
  }
  if (auto res = gz_writer.close(); !res) {
    return fail(res.error().kind, "close " + gz_name + ": " + res.error().message,
                res.error().code);
  }

  auto trace_sha = file_sha256(gz_path);
  if (!trace_sha) {
    return fail(trace_sha.error().kind, "hash " + gz_name + ": " + trace_sha.error().message,
                trace_sha.error().code);
  }

  TraceMeta meta{
      .schema = std::string(kTraceSchemaV2),
      .source = "synthetic",
      .n_days = cfg.n_days,
      .n_objects = cfg.n_objects,
      .trace_sha256 = std::move(*trace_sha),
      .generator_config_sha256 = std::string(cfg_sha256),
      .seed = cfg.seed,
  };
  if (auto res = write_meta_file(out_dir / "trace.meta.json", meta, open_fn); !res) {
    return std::unexpected(res.error());
  }
  return meta;
}

}  // namespace tiering::algo
