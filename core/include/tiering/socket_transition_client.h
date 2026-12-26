// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once
#include <chrono>
#include <stop_token>
#include <string>

#include "tiering/clock.h"
#include "tiering/error.h"
#include "tiering/transition.h"
#include "tiering/transition_protocol.h"

namespace tiering {
class SocketTransitionClient final : public TransitionClient {
 public:
  SocketTransitionClient(std::string path, const Clock& clock,
                         std::chrono::nanoseconds connect_timeout = std::chrono::seconds(5));
  Result<TransitionResponse> discover(const TransitionRequest&, std::chrono::nanoseconds,
                                      std::stop_token) override;
  Result<TransitionResponse> transition(const TransitionRequest&, std::chrono::nanoseconds,
                                        std::stop_token) override;

 private:
  Result<TransitionResponse> call(TransitionOp, const TransitionRequest&, std::chrono::nanoseconds,
                                  const std::stop_token&) const;
  std::string path_;
  const Clock& clock_;
  std::chrono::nanoseconds connect_timeout_;
};
}  // namespace tiering
