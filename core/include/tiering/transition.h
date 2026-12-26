// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <chrono>
#include <cstdint>
#include <optional>
#include <stop_token>
#include <string>

#include "tiering/error.h"
#include "tiering/identity.h"

namespace tiering {

// Values are part of the wire protocol.
enum class TransitionOutcome : std::uint8_t {
  kDiscovered = 1,
  kCompleted = 2,
  kAlreadyInTarget = 3,
  kStale = 4,  // The object changed; the transition was not published.
  kNotFound = 5,
  kBusy = 6,  // The daemon is already moving this object.
  kOverloaded = 7,
  kRetryable = 8,
  kUnknown = 9,  // Read the object's state again before deciding anything.
  kInvalidRequest = 10,
  kUnsupported = 11,
  kInternalError = 12,
  kShuttingDown = 13,
};

struct TransitionRequest {
  std::string job_id;
  ObjectId object;
  std::string bucket_name;
  std::string target_storage_class;  // Empty for discover.
  std::optional<std::uint64_t> expected_mtime_ns;

  bool operator==(const TransitionRequest&) const = default;
};

// What the daemon read from RGW before it acted.
struct ObjectSnapshot {
  std::uint64_t mtime_ns = 0;
  std::uint64_t olh_epoch = 0;
  std::uint64_t size = 0;
  std::string storage_class;
  bool has_id_tag = false;  // Without a real ID tag an overwrite cannot be detected.
  bool is_current = false;

  bool operator==(const ObjectSnapshot&) const = default;
};

struct TransitionResponse {
  TransitionOutcome outcome = TransitionOutcome::kInternalError;
  std::int32_t error_code = 0;  // 0 or a negative errno.
  std::optional<ObjectSnapshot> snapshot;
  std::uint64_t duration_us = 0;
  std::string job_id;
  std::string message;  // For people; never parse it.

  bool operator==(const TransitionResponse&) const = default;
};

// Client side of transitiond. An error means there was no usable reply: once a transition request
// may have been sent, the object may still be moving, and the error is kUnknownOutcome.
class TransitionClient {
 public:
  virtual ~TransitionClient() = default;

  virtual Result<TransitionResponse> discover(const TransitionRequest& request,
                                              std::chrono::nanoseconds timeout,
                                              std::stop_token stop) = 0;
  virtual Result<TransitionResponse> transition(const TransitionRequest& request,
                                                std::chrono::nanoseconds timeout,
                                                std::stop_token stop) = 0;
};

}  // namespace tiering
