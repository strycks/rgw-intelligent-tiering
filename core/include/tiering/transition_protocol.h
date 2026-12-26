// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "tiering/error.h"
#include "tiering/transition.h"

namespace tiering {

inline constexpr std::array<std::uint8_t, 4> kTransitionMagic = {'R', 'G', 'W', 'T'};
inline constexpr std::uint8_t kTransitionVersion = 0x01;

inline constexpr std::uint8_t kTransitionMsgDiscover = 0x01;
inline constexpr std::uint8_t kTransitionMsgTransition = 0x02;
inline constexpr std::uint8_t kTransitionMsgResponse = 0x81;

inline constexpr std::size_t kTransitionHeaderSize = 12;
inline constexpr std::size_t kTransitionMaxRequestPayload = 8192;
inline constexpr std::size_t kTransitionMaxResponsePayload = 4096;

inline constexpr std::uint8_t kTransitionReqFlagHasExpectedMtime = 0x01;

inline constexpr std::uint8_t kTransitionSnapshotPresent = 0x01;
inline constexpr std::uint8_t kTransitionSnapshotIdTagReal = 0x02;
inline constexpr std::uint8_t kTransitionSnapshotIsCurrent = 0x04;

// Error code returned with TransitionOutcome::kNotFound when the bucket instance itself is missing.
inline constexpr std::int32_t kErrorCodeNoSuchBucket = -2002;

enum class TransitionOp : std::uint8_t {
  kDiscover = kTransitionMsgDiscover,
  kTransition = kTransitionMsgTransition,
};

struct TransitionHeader {
  std::uint8_t version = 0;
  std::uint8_t msg_type = 0;
  std::uint32_t payload_len = 0;

  bool operator==(const TransitionHeader&) const = default;
};

struct DecodedTransitionRequest {
  TransitionOp op = TransitionOp::kDiscover;
  TransitionRequest request;

  bool operator==(const DecodedTransitionRequest&) const = default;
};

bool is_valid_transition_outcome(std::uint8_t raw) noexcept;
std::string transition_outcome_name(TransitionOutcome outcome);

// Returns true when `response` represents a missing bucket instance rather than a missing object.
bool is_bucket_not_found(const TransitionResponse& response) noexcept;

// Encodes canonical length-prefixed in-flight deduplication identity `(tenant, bucket_instance_id,
// storage_key)`.
Result<std::string> canonical_inflight_key(std::string_view tenant,
                                           std::string_view bucket_instance_id,
                                           std::string_view storage_key);

// Validates and decodes the 12-byte RGWT frame header, including the payload length limit for the
// frame type (8192 bytes for requests, 4096 bytes for responses).
Result<TransitionHeader> decode_transition_header(std::span<const std::byte> data);

// Validates and encodes an RGWT request frame in big-endian byte order.
Result<std::vector<std::byte>> encode_transition_request(TransitionOp op,
                                                         const TransitionRequest& request);

// Validates and decodes an RGWT request frame.
Result<DecodedTransitionRequest> decode_transition_request(std::span<const std::byte> frame);

// Validates and encodes an RGWT response frame in big-endian byte order.
Result<std::vector<std::byte>> encode_transition_response(const TransitionResponse& response);

// Validates and decodes an RGWT response frame.
// When SNAPSHOT_PRESENT is 0, mtime_ns, olh_epoch, size and storage_class must be zero/empty;
// ID_TAG_REAL and IS_CURRENT are ignored and an empty snapshot is returned.
Result<TransitionResponse> decode_transition_response(std::span<const std::byte> frame);

}  // namespace tiering
