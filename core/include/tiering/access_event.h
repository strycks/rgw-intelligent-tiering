// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "tiering/error.h"
#include "tiering/identity.h"

namespace tiering {

inline constexpr std::array<std::uint8_t, 4> kAccessEventMagic = {'R', 'G', 'W', 'A'};
inline constexpr std::uint8_t kAccessEventVersion = 0x01;
inline constexpr std::uint8_t kAccessEventFlags = 0x00;
inline constexpr std::size_t kAccessEventHeaderSize = 12;
inline constexpr std::size_t kAccessEventMaxPayloadSize = 4096;
inline constexpr std::size_t kAccessEventMaxPacketSize =
    kAccessEventHeaderSize + kAccessEventMaxPayloadSize;

// Decoded payload of an RGWA v1 access-event datagram.
struct AccessEvent {
  BucketId bucket;
  std::string bucket_name;
  std::string object_name;
  char kind = 'u';  // 'u' for null/unversioned, 'v' for a non-null version ID.
  std::string instance;

  bool operator==(const AccessEvent&) const = default;
};

// Serializes an RGWA v1 datagram in big-endian byte order.
// `max_payload_bytes` defaults to 4096; values of 0 or greater than 4096 are clamped to 4096.
Result<std::vector<std::byte>> encode_access_event(
    const AccessEvent& event, std::size_t max_payload_bytes = kAccessEventMaxPayloadSize);

// Parses and validates an RGWA v1 datagram.
// `max_payload_bytes` defaults to 4096; values of 0 or greater than 4096 are clamped to 4096.
Result<AccessEvent> decode_access_event(std::span<const std::byte> data,
                                        std::size_t max_payload_bytes = kAccessEventMaxPayloadSize);

}  // namespace tiering
