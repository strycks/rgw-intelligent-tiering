// SPDX-License-Identifier: LGPL-2.1-or-later

#include "signals.h"

#include <signal.h>

#include <cerrno>
#include <csignal>
#include <cstring>

namespace rgw::tier::transition {

int block_shutdown_signals(sigset_t* out_set) noexcept {
  struct sigaction sa{};
  sa.sa_handler = SIG_IGN;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = 0;
  if (sigaction(SIGPIPE, &sa, nullptr) != 0) {
    return -errno;
  }

  sigset_t mask;
  sigemptyset(&mask);
  sigaddset(&mask, SIGTERM);
  sigaddset(&mask, SIGINT);
  sigaddset(&mask, SIGHUP);

  int r = pthread_sigmask(SIG_BLOCK, &mask, nullptr);
  if (r != 0) {
    return -r;
  }

  if (out_set != nullptr) {
    *out_set = mask;
  }
  return 0;
}

}  // namespace rgw::tier::transition
