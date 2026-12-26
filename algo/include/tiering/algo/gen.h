// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "tiering/algo/trace.h"
#include "tiering/error.h"

namespace tiering::algo {

inline constexpr std::string_view kSyntheticSchemaV3 = "rgw-tiering-algo/synthetic/v3";

struct LogNormalConfig {
  double mu = 0.0;
  double sigma = 0.0;
};

struct TauDistribution {
  LogNormalConfig lognormal;
};

struct DecayConfig {
  TauDistribution tau_days;
};

struct PeriodicConfig {
  std::vector<std::int64_t> periods;
  double peak_mult = 0.0;
  double off_mult = 0.0;
};

struct WriteOnceConfig {
  TauDistribution tau_days;
};

struct BurstConfig {
  double p_burst = 0.0;
  double burst_len_mean = 0.0;
  double burst_mult = 0.0;
};

struct GeneratorConfig {
  std::string schema;
  std::string note;
  std::int64_t seed = 0;
  std::int64_t n_objects = 0;
  std::int64_t n_days = 0;
  double zipf_s = 0.0;
  double total_reads_per_day = 0.0;
  std::map<std::string, double> class_weights;
  std::optional<DecayConfig> decay;
  std::optional<PeriodicConfig> periodic;
  std::optional<WriteOnceConfig> write_once;
  BurstConfig burst;
};

struct LoadedGeneratorConfig {
  GeneratorConfig config;
  std::string sha256;
};

// Abstraction over file output so tests can inject write, flush, and close failures.
class FileWriter {
 public:
  virtual ~FileWriter() = default;
  virtual Result<void> write(std::string_view data) = 0;
  virtual Result<void> flush() = 0;
  virtual Result<void> close() = 0;
};

using FileWriterOpener =
    std::function<Result<std::unique_ptr<FileWriter>>(const std::filesystem::path&)>;

// Validates a GeneratorConfig's values and active class requirements.
Result<void> validate_generator_config(const GeneratorConfig& cfg);

// Strictly loads and validates a synthetic/v3 JSON config file, returning the config and the
// SHA-256 hex digest of its raw bytes.
Result<LoadedGeneratorConfig> load_generator_config(const std::filesystem::path& path);

// Generates trace.csv.gz (deterministic gzip header: no time, no name, OS 255) and trace.meta.json
// inside out_dir. Uncompressed CSV output is byte-identical to the Go generator. Memory stays
// bounded by the single row being formatted. When opener is empty, writes regular files.
Result<TraceMeta> generate_trace(const GeneratorConfig& cfg, std::string_view cfg_sha256,
                                 const std::filesystem::path& out_dir,
                                 const FileWriterOpener& opener = {});

}  // namespace tiering::algo
