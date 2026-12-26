// SPDX-License-Identifier: LGPL-2.1-or-later
#include <fcntl.h>
#include <gtest/gtest.h>
#include <spawn.h>
#include <stdlib.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <cstddef>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

extern char** environ;

namespace tiering::algo {
namespace {

class TempDir {
 public:
  explicit TempDir(std::string_view tag) {
    std::string tmpl = (std::filesystem::temp_directory_path() / "tiering_cli_test_").string();
    tmpl.append(tag);
    tmpl.append("_XXXXXX");
    char* created = mkdtemp(tmpl.data());
    if (created == nullptr) {
      throw std::runtime_error("mkdtemp failed");
    }
    path_ = created;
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

struct ProcResult {
  int exit_code = -1;
  std::string stderr_text;
};

ProcResult run_sim(std::vector<std::string> args) {
  std::array<int, 2> err_pipe{-1, -1};
  EXPECT_EQ(pipe2(err_pipe.data(), O_CLOEXEC), 0);

  posix_spawn_file_actions_t actions{};
  posix_spawn_file_actions_init(&actions);
  posix_spawn_file_actions_adddup2(&actions, err_pipe[1], STDERR_FILENO);

  std::vector<std::string> full_args;
  full_args.push_back(TIERING_SIM_BIN);
  full_args.insert(full_args.end(), args.begin(), args.end());
  std::vector<char*> argv;
  argv.reserve(full_args.size() + 1U);
  for (auto& s : full_args) {
    argv.push_back(s.data());
  }
  argv.push_back(nullptr);

  pid_t pid = -1;
  const int spawn_rc = posix_spawn(&pid, TIERING_SIM_BIN, &actions, nullptr, argv.data(), environ);
  posix_spawn_file_actions_destroy(&actions);
  close(err_pipe[1]);

  ProcResult out;
  if (spawn_rc != 0) {
    close(err_pipe[0]);
    return out;
  }

  std::array<char, 4096> buf{};
  for (;;) {
    const ssize_t n = read(err_pipe[0], buf.data(), buf.size());
    if (n <= 0) {
      break;
    }
    out.stderr_text.append(buf.data(), static_cast<std::size_t>(n));
  }
  close(err_pipe[0]);

  int status = 0;
  waitpid(pid, &status, 0);
  if (WIFEXITED(status)) {
    out.exit_code = WEXITSTATUS(status);
  }
  return out;
}

TEST(Cli, MatchesGoGenFlagTerminationAndHelp) {
  const std::string tiny =
      (std::filesystem::path(TIERING_ALGO_EXAMPLE_DIR) / "synthetic" / "tiny.json").string();

  {
    TempDir dir("double_dash");
    const auto res = run_sim({"gen", "--config", tiny, "--out-dir", dir.path().string(), "--"});
    EXPECT_EQ(res.exit_code, 0) << res.stderr_text;
    EXPECT_TRUE(std::filesystem::exists(dir.path() / "trace.csv.gz"));
    EXPECT_TRUE(std::filesystem::exists(dir.path() / "trace.meta.json"));
  }
  {
    TempDir dir("double_dash_trailing");
    const auto res =
        run_sim({"gen", "--config", tiny, "--out-dir", dir.path().string(), "--", "--bogus"});
    EXPECT_EQ(res.exit_code, 0) << res.stderr_text;
  }
  {
    TempDir dir("positional_trailing");
    const auto res =
        run_sim({"gen", "--config", tiny, "--out-dir", dir.path().string(), "extra", "--bogus"});
    EXPECT_EQ(res.exit_code, 0) << res.stderr_text;
  }
  for (const std::string flag : {"-h", "--h", "--help", "-help", "-h=true"}) {
    const auto res = run_sim({"gen", flag});
    EXPECT_EQ(res.exit_code, 1);
    EXPECT_NE(res.stderr_text.find("Usage of gen:"), std::string::npos) << res.stderr_text;
    EXPECT_NE(res.stderr_text.find("error: gen: flag: help requested"), std::string::npos)
        << res.stderr_text;
  }
  {
    const auto res = run_sim({"gen", "--bogus=x"});
    EXPECT_EQ(res.exit_code, 1);
    EXPECT_NE(res.stderr_text.find("flag provided but not defined: -bogus"), std::string::npos)
        << res.stderr_text;
  }
  {
    const auto res = run_sim({"gen", "---bad"});
    EXPECT_EQ(res.exit_code, 1);
    EXPECT_NE(res.stderr_text.find("bad flag syntax: ---bad"), std::string::npos)
        << res.stderr_text;
  }
  {
    const auto res = run_sim({"gen", "-unknown"});
    EXPECT_EQ(res.exit_code, 1);
    EXPECT_NE(res.stderr_text.find("flag provided but not defined: -unknown"), std::string::npos)
        << res.stderr_text;
  }
  {
    const auto res = run_sim({"gen", "--config"});
    EXPECT_EQ(res.exit_code, 1);
    EXPECT_NE(res.stderr_text.find("flag needs an argument: -config"), std::string::npos)
        << res.stderr_text;
  }
  {
    const auto res = run_sim({"gen"});
    EXPECT_EQ(res.exit_code, 1);
    EXPECT_NE(res.stderr_text.find("both --config and --out-dir must be specified"),
              std::string::npos)
        << res.stderr_text;
  }
  {
    const auto res = run_sim({"nope"});
    EXPECT_EQ(res.exit_code, 1);
  }
}

}  // namespace
}  // namespace tiering::algo
