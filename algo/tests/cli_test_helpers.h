// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <fcntl.h>
#include <gtest/gtest.h>
#include <poll.h>
#include <spawn.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "temp_dir.h"
#include "tiering/algo/trace.h"
#include "tiering/go_json.h"

extern char** environ;

namespace tiering::algo::cli_test {

struct ProcResult {
  int exit_code = -1;
  std::string stdout_text;
  std::string stderr_text;
};

inline ProcResult run_program(const char* bin, const std::vector<std::string>& args,
                              const std::filesystem::path& cwd = {}) {
  std::array<int, 2> out_pipe{-1, -1};
  std::array<int, 2> err_pipe{-1, -1};
  EXPECT_EQ(::pipe2(out_pipe.data(), O_CLOEXEC), 0);
  EXPECT_EQ(::pipe2(err_pipe.data(), O_CLOEXEC), 0);

  posix_spawn_file_actions_t actions{};
  posix_spawn_file_actions_init(&actions);
  posix_spawn_file_actions_adddup2(&actions, out_pipe[1], STDOUT_FILENO);
  posix_spawn_file_actions_adddup2(&actions, err_pipe[1], STDERR_FILENO);
  if (!cwd.empty()) {
    posix_spawn_file_actions_addchdir_np(&actions, cwd.c_str());
  }

  std::vector<std::string> full_args;
  full_args.emplace_back(bin);
  full_args.insert(full_args.end(), args.begin(), args.end());
  std::vector<char*> argv;
  argv.reserve(full_args.size() + 1U);
  for (auto& s : full_args) {
    argv.push_back(s.data());
  }
  argv.push_back(nullptr);

  pid_t pid = -1;
  const int spawn_rc = ::posix_spawn(&pid, bin, &actions, nullptr, argv.data(), environ);
  posix_spawn_file_actions_destroy(&actions);
  ::close(out_pipe[1]);
  ::close(err_pipe[1]);

  ProcResult out;
  if (spawn_rc != 0) {
    ::close(out_pipe[0]);
    ::close(err_pipe[0]);
    return out;
  }

  // Drain stdout and stderr together so a full stderr pipe cannot deadlock a live child.
  std::array<pollfd, 2> fds{
      pollfd{.fd = out_pipe[0], .events = POLLIN, .revents = 0},
      pollfd{.fd = err_pipe[0], .events = POLLIN, .revents = 0},
  };
  std::array<char, 4096> buf{};
  int open_count = 2;
  while (open_count > 0) {
    const int ready = ::poll(fds.data(), fds.size(), -1);
    if (ready < 0) {
      if (errno == EINTR) {
        continue;
      }
      break;
    }
    for (std::size_t i = 0; i < fds.size(); ++i) {
      if (fds[i].fd < 0 || fds[i].revents == 0) {
        continue;
      }
      ssize_t n = 0;
      do {
        n = ::read(fds[i].fd, buf.data(), buf.size());
      } while (n < 0 && errno == EINTR);
      if (n > 0) {
        std::string& dst = (i == 0) ? out.stdout_text : out.stderr_text;
        dst.append(buf.data(), static_cast<std::size_t>(n));
      } else {
        ::close(fds[i].fd);
        fds[i].fd = -1;
        --open_count;
      }
    }
  }
  for (auto& pfd : fds) {
    if (pfd.fd >= 0) {
      ::close(pfd.fd);
    }
  }

  int status = 0;
  pid_t waited = -1;
  do {
    waited = ::waitpid(pid, &status, 0);
  } while (waited < 0 && errno == EINTR);
  EXPECT_EQ(waited, pid);
  if (waited == pid && WIFEXITED(status)) {
    out.exit_code = WEXITSTATUS(status);
  }
  return out;
}

inline ProcResult run_sim(const std::vector<std::string>& args,
                          const std::filesystem::path& cwd = {}) {
  return run_program(TIERING_SIM_BIN, args, cwd);
}

inline ProcResult run_sim_with_umask(std::string_view mask, const std::vector<std::string>& args) {
  std::string cmd = "umask ";
  cmd.append(mask);
  cmd.append(" && exec \"$@\"");
  std::vector<std::string> sh_args{"-c", cmd, "sh", TIERING_SIM_BIN};
  sh_args.insert(sh_args.end(), args.begin(), args.end());
  return run_program("/bin/sh", sh_args);
}

inline std::string quote_json(std::string_view s) {
  std::string out;
  go_json_append_string(out, s, false);
  return out;
}

inline std::string read_bytes(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  EXPECT_TRUE(in.is_open()) << path;
  std::ostringstream buf;
  buf << in.rdbuf();
  return buf.str();
}

inline void write_bytes(const std::filesystem::path& path, std::string_view data) {
  std::filesystem::create_directories(path.parent_path());
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  ASSERT_TRUE(out.is_open()) << path;
  out.write(data.data(), static_cast<std::streamsize>(data.size()));
  ASSERT_TRUE(out.good()) << path;
}

struct FsSnapshot {
  std::set<std::string> dirs;
  std::map<std::string, std::string> files;
};

inline FsSnapshot take_snapshot(const std::filesystem::path& root) {
  FsSnapshot snap;
  for (const auto& entry : std::filesystem::recursive_directory_iterator(root)) {
    const std::string rel = std::filesystem::relative(entry.path(), root).string();
    if (entry.is_directory()) {
      snap.dirs.insert(rel);
    } else if (entry.is_regular_file()) {
      const auto h = file_sha256(entry.path());
      EXPECT_TRUE(h.has_value()) << entry.path();
      if (h) {
        snap.files.emplace(rel, *h);
      }
    }
  }
  return snap;
}

struct PipelineSetup {
  TempDir root{"cli_pipe"};
  std::filesystem::path tiny_config;
  std::filesystem::path trace_dir;
  std::filesystem::path trace_path;
  std::filesystem::path cost_path;
  std::filesystem::path policy_path;
  std::filesystem::path exp_path;
  std::filesystem::path opt_path;
  std::filesystem::path sweep_path;
  std::filesystem::path full_path;
  std::filesystem::path prop_dir;
  std::filesystem::path run_dir;
};

inline void init_pipeline(PipelineSetup& s, bool include_1mib = false, bool use_go_trace = false) {
  const std::filesystem::path examples(TIERING_ALGO_EXAMPLE_DIR);
  s.tiny_config = examples / "synthetic" / "tiny.json";
  s.cost_path = s.root.path() / "cost.json";
  s.policy_path = s.root.path() / "policy.json";
  std::filesystem::copy_file(examples / "cost.aws-us-east-1.json", s.cost_path);
  std::filesystem::copy_file(examples / "base_policy.json", s.policy_path);

  s.trace_dir = s.root.path() / "trace";
  if (use_go_trace) {
    const std::filesystem::path go_trace =
        std::filesystem::path(TIERING_ALGO_FIXTURE_DIR) / "go_tiny_trace";
    std::filesystem::create_directories(s.trace_dir);
    std::filesystem::copy_file(go_trace / "trace.csv.gz", s.trace_dir / "trace.csv.gz");
    std::filesystem::copy_file(go_trace / "trace.meta.json", s.trace_dir / "trace.meta.json");
  } else {
    const auto gen_res =
        run_sim({"gen", "--config", s.tiny_config.string(), "--out-dir", s.trace_dir.string()});
    ASSERT_EQ(gen_res.exit_code, 0) << gen_res.stderr_text;
    ASSERT_TRUE(gen_res.stdout_text.empty());
  }
  s.trace_path = s.trace_dir / "trace.csv.gz";

  const std::string cats =
      include_1mib ? R"([{"name":"4KiB","size_bytes":4096},{"name":"1MiB","size_bytes":1048576}])"
                   : R"([{"name":"4KiB","size_bytes":4096}])";
  const std::string exp_json =
      std::string(R"({"schema":"rgw-tiering-algo/experiment/v3","trace":)") +
      quote_json(s.trace_path.string()) + R"(,"cost":)" + quote_json(s.cost_path.string()) +
      R"(,"base_policy":)" + quote_json(s.policy_path.string()) + R"(,"size_categories":)" + cats +
      R"(,"warmup_days":2,"train_fraction":0.5,"objective":{"minimize":"total_cost","constraints":[]},)"
      R"("alpha_grid":[0.3,0.5],"refine_rounds":0,"refine_top":2,"refine_points":2,)"
      R"("theta_grid":{"min":0.1,"max":2.0,"rel_step":1.0,"max_points":32},)"
      R"("k_per_alpha":2,"top_k":2,"cd":{"restarts":1,"max_rounds":1,"seed":7},)"
      R"("workers":1,"max_objects":50,"max_records":50000})";
  s.exp_path = s.root.path() / "experiment.json";
  write_bytes(s.exp_path, exp_json);

  s.opt_path = s.root.path() / "opt.json";
  s.sweep_path = s.root.path() / "sweep.json";
  s.full_path = s.root.path() / "full.json";
  s.prop_dir = s.root.path() / "proposal";
  s.run_dir = s.root.path() / "run";

  const auto opt_res = run_sim({"opt", "--experiment", s.exp_path.string(), "--category", "4KiB",
                                "--out", s.opt_path.string()});
  ASSERT_EQ(opt_res.exit_code, 0) << opt_res.stderr_text;
  const auto sw_res = run_sim({"sweep", "--experiment", s.exp_path.string(), "--category", "4KiB",
                               "--opt", s.opt_path.string(), "--out", s.sweep_path.string()});
  ASSERT_EQ(sw_res.exit_code, 0) << sw_res.stderr_text;
  const auto sim_res =
      run_sim({"simulate", "--experiment", s.exp_path.string(), "--category", "4KiB", "--sweep",
               s.sweep_path.string(), "--opt", s.opt_path.string(), "--out", s.full_path.string()});
  ASSERT_EQ(sim_res.exit_code, 0) << sim_res.stderr_text;
  const auto prop_res =
      run_sim({"propose", "--experiment", s.exp_path.string(), "--category", "4KiB", "--full",
               s.full_path.string(), "--out-dir", s.prop_dir.string()});
  ASSERT_EQ(prop_res.exit_code, 0) << prop_res.stderr_text;
  const auto run_res = run_sim({"run", "--experiment", s.exp_path.string(), "--out-dir",
                                s.run_dir.string(), "--run-id", "RUN_PREP"});
  ASSERT_EQ(run_res.exit_code, 0) << run_res.stderr_text;
}

inline std::string write_minimal_gen_exp(const std::filesystem::path& dir,
                                         const std::filesystem::path& cost_path,
                                         const std::filesystem::path& pol_path,
                                         const std::string& cats_json,
                                         const std::string& alphas_json = "[0.5]",
                                         int workers = 1) {
  const std::filesystem::path examples(TIERING_ALGO_EXAMPLE_DIR);
  const auto tiny = std::filesystem::absolute(examples / "synthetic" / "tiny.json");
  std::filesystem::copy_file(examples / "cost.aws-us-east-1.json", cost_path);
  std::filesystem::copy_file(examples / "base_policy.json", pol_path);
  const auto exp_path = dir / "experiment.json";
  const std::string json =
      std::string(R"({"schema":"rgw-tiering-algo/experiment/v3","generator_config":)") +
      quote_json(tiny.string()) + R"(,"cost":)" + quote_json(cost_path.string()) +
      R"(,"base_policy":)" + quote_json(pol_path.string()) + R"(,"size_categories":)" + cats_json +
      R"(,"warmup_days":2,"train_fraction":0.6,"objective":{"minimize":"total_cost","constraints":[]},)"
      R"("alpha_grid":)" +
      alphas_json +
      R"(,"refine_rounds":0,"refine_top":1,"refine_points":2,)"
      R"("theta_grid":{"min":0.01,"max":10.0,"rel_step":0.1,"max_points":200},)"
      R"("k_per_alpha":1,"top_k":1,"cd":{"restarts":1,"max_rounds":1,"seed":101},)"
      R"("workers":)" +
      std::to_string(workers) + R"(,"max_objects":50,"max_records":50000})";
  write_bytes(exp_path, json);
  return exp_path.string();
}

}  // namespace tiering::algo::cli_test
