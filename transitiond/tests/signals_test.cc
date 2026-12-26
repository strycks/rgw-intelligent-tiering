// SPDX-License-Identifier: LGPL-2.1-or-later

#include "daemon/signals.h"

#include <dirent.h>
#include <gtest/gtest.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <latch>
#include <mutex>
#include <string>
#include <thread>

#include "daemon/log_sink.h"

namespace rgw::tier::transition {

TEST(Signals, SignalsMaskAndDelivery) {
  sigset_t blocked_mask;
  int r = block_shutdown_signals(&blocked_mask);
  ASSERT_EQ(r, 0);

  // 1. SIGPIPE disposition must be SIG_IGN
  struct sigaction old_sa{};
  ASSERT_EQ(sigaction(SIGPIPE, nullptr, &old_sa), 0);
  ASSERT_TRUE(old_sa.sa_handler == SIG_IGN);

  // SIGUSR1 disposition must remain unchanged (SIG_DFL)
  struct sigaction usr1_sa{};
  ASSERT_EQ(sigaction(SIGUSR1, nullptr, &usr1_sa), 0);
  ASSERT_TRUE(usr1_sa.sa_handler == SIG_DFL);
  ASSERT_FALSE(sigismember(&blocked_mask, SIGUSR1));

  // Create LogSink and start it (writer thread created)
  int pipe_fds[2];
  ASSERT_EQ(pipe(pipe_fds), 0);
  LogSink sink(pipe_fds[1], 16);
  sink.start();
  ASSERT_TRUE(sink.try_emit("{\"event\":\"mask_probe\"}"));

  // Create an additional thread
  std::latch worker_started(1);
  std::mutex worker_mu;
  std::condition_variable worker_cv;
  bool worker_stop = false;
  std::jthread worker([&]() {
    worker_started.count_down();
    std::unique_lock lock(worker_mu);
    worker_cv.wait(lock, [&] { return worker_stop; });
  });

  // Wait until both the extra worker and the LogSink writer thread are visibly running.
  worker_started.wait();
  const auto sink_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (sink.written() == 0) {
    ASSERT_LT(std::chrono::steady_clock::now(), sink_deadline);
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  // 2. Read /proc/self/task/*/status and verify SigBlk contains SIGHUP(1), SIGINT(2), SIGTERM(15)
  // -> 0x4003
  DIR* task_dir = opendir("/proc/self/task");
  ASSERT_TRUE(task_dir != nullptr);
  struct dirent* entry = nullptr;
  int checked_tasks = 0;

  while ((entry = readdir(task_dir)) != nullptr) {
    if (entry->d_name[0] == '.') {
      continue;
    }
    std::string path = std::string("/proc/self/task/") + entry->d_name + "/status";
    std::ifstream f(path);
    if (!f.is_open()) {
      continue;
    }

    std::string line;
    bool found_sigblk = false;
    uint64_t sigblk_val = 0;
    while (std::getline(f, line)) {
      if (line.rfind("SigBlk:", 0) == 0) {
        size_t colon = line.find(':');
        std::string val_str = line.substr(colon + 1);
        sigblk_val = std::stoull(val_str, nullptr, 16);
        found_sigblk = true;
        break;
      }
    }
    ASSERT_TRUE(found_sigblk);
    // 0x4003 = (1<<(1-1)) | (1<<(2-1)) | (1<<(15-1))
    ASSERT_EQ(sigblk_val & 0x4003ULL, 0x4003ULL);
    ++checked_tasks;
  }
  closedir(task_dir);
  // Main thread + LogSink writer thread + worker thread => at least 3 tasks
  ASSERT_TRUE(checked_tasks >= 3);

  // 3. Send kill(getpid(), SIGTERM) and verify sigtimedwait receives it while process remains alive
  ASSERT_EQ(kill(getpid(), SIGTERM), 0);

  struct timespec ts{};
  ts.tv_sec = 1;
  ts.tv_nsec = 0;
  siginfo_t info{};
  int received_sig = sigtimedwait(&blocked_mask, &info, &ts);
  ASSERT_EQ(received_sig, SIGTERM);

  {
    const std::scoped_lock lock(worker_mu);
    worker_stop = true;
  }
  worker_cv.notify_all();
  if (worker.joinable()) {
    worker.join();
  }
  sink.stop(std::chrono::steady_clock::now() + std::chrono::seconds(5));
  close(pipe_fds[0]);
  close(pipe_fds[1]);
}

TEST(Signals, SigwaitSubprocess) {
  pid_t pid = fork();
  ASSERT_TRUE(pid >= 0);
  if (pid == 0) {
    // Child process
    sigset_t sigmask;
    if (block_shutdown_signals(&sigmask) != 0) {
      std::_Exit(10);
    }

    std::atomic<bool> thread_mask_ok{false};
    std::latch worker_ready(1);
    std::jthread worker([&]() {
      sigset_t m;
      if (pthread_sigmask(SIG_BLOCK, nullptr, &m) == 0) {
        if (sigismember(&m, SIGHUP) && sigismember(&m, SIGINT) && sigismember(&m, SIGTERM)) {
          thread_mask_ok.store(true);
        }
      }
      worker_ready.count_down();
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      kill(getpid(), SIGHUP);
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      kill(getpid(), SIGTERM);
    });

    worker_ready.wait();

    int sig1 = 0;
    int r1 = sigwait(&sigmask, &sig1);
    if (r1 != 0 || sig1 != SIGHUP) {
      std::_Exit(11);
    }

    int sig2 = 0;
    int r2 = sigwait(&sigmask, &sig2);
    if (r2 != 0 || sig2 != SIGTERM) {
      std::_Exit(12);
    }

    worker.join();
    if (!thread_mask_ok.load()) {
      std::_Exit(13);
    }

    std::_Exit(0);
  }

  int status = 0;
  pid_t waited = waitpid(pid, &status, 0);
  ASSERT_EQ(waited, pid);
  ASSERT_TRUE(WIFEXITED(status));
  ASSERT_EQ(WEXITSTATUS(status), 0);
}

}  // namespace rgw::tier::transition
