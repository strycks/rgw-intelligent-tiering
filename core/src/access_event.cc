// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/access_event.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tiering/error.h"
#include "tiering/storage_key.h"

namespace tiering {
namespace {

bool contains_byte(std::string_view s, std::uint8_t target) noexcept {
  for (const char ch : s) {
    if (static_cast<std::uint8_t>(ch) == target) {
      return true;
    }
  }
  return false;
}

std::size_t clamp_max_payload(std::size_t limit) noexcept {
  if (limit == 0 || limit > kAccessEventMaxPayloadSize) {
    return kAccessEventMaxPayloadSize;
  }
  return limit;
}

std::uint32_t read_u32_be(std::span<const std::byte> src) noexcept {
  return (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(src[0])) << 24) |
         (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(src[1])) << 16) |
         (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(src[2])) << 8) |
         static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(src[3]));
}

void append_u32_be(std::vector<std::byte>& out, std::uint32_t value) {
  out.push_back(static_cast<std::byte>((value >> 24) & 0xFFU));
  out.push_back(static_cast<std::byte>((value >> 16) & 0xFFU));
  out.push_back(static_cast<std::byte>((value >> 8) & 0xFFU));
  out.push_back(static_cast<std::byte>(value & 0xFFU));
}

void append_lp(std::vector<std::byte>& out, std::string_view s) {
  append_u32_be(out, static_cast<std::uint32_t>(s.size()));
  for (const char ch : s) {
    out.push_back(static_cast<std::byte>(static_cast<std::uint8_t>(ch)));
  }
}

Result<std::string> read_lp(std::span<const std::byte> payload, std::size_t& offset) {
  if (payload.size() - offset < 4) {
    return fail(ErrorKind::kInvalid, "truncated length prefix in access event payload");
  }
  const std::uint32_t len = read_u32_be(payload.subspan(offset, 4));
  offset += 4;
  if (static_cast<std::size_t>(len) > payload.size() - offset) {
    return fail(ErrorKind::kInvalid, "truncated field in access event payload");
  }
  std::string out;
  out.reserve(len);
  for (const std::byte b : payload.subspan(offset, len)) {
    out.push_back(static_cast<char>(std::to_integer<std::uint8_t>(b)));
  }
  offset += len;
  return out;
}

Result<void> validate_event(const AccessEvent& event) {
  if (event.bucket.instance.empty() || event.bucket_name.empty() || event.object_name.empty()) {
    return fail(ErrorKind::kInvalid,
                "bucket instance, bucket name and object name must not be empty");
  }
  if (contains_byte(event.bucket.tenant, kStorageKeyDelimiter) ||
      contains_byte(event.bucket.instance, kStorageKeyDelimiter) ||
      contains_byte(event.bucket_name, kStorageKeyDelimiter) ||
      contains_byte(event.object_name, kStorageKeyDelimiter) ||
      contains_byte(event.instance, kStorageKeyDelimiter)) {
    return fail(ErrorKind::kInvalid, "access event field contains forbidden 0xFF byte");
  }
  if (!is_valid_utf8(event.object_name)) {
    return fail(ErrorKind::kInvalid, "access event object name is not valid UTF-8");
  }
  if (contains_byte(event.bucket.tenant, 0x00) || contains_byte(event.bucket.instance, 0x00) ||
      contains_byte(event.bucket_name, 0x00) || contains_byte(event.object_name, 0x00) ||
      contains_byte(event.instance, 0x00)) {
    return fail(ErrorKind::kInvalid, "access event field contains embedded NUL byte");
  }
  if (event.kind == 'u') {
    if (!event.instance.empty()) {
      return fail(ErrorKind::kInvalid, "unversioned access event must have empty instance");
    }
    return {};
  }
  if (event.kind == 'v') {
    if (event.instance.empty() || event.instance == "null") {
      return fail(ErrorKind::kInvalid,
                  "versioned access event requires non-empty non-'null' instance");
    }
    return {};
  }
  return fail(ErrorKind::kInvalid, "access event kind must be 'u' or 'v'");
}

}  // namespace

Result<std::vector<std::byte>> encode_access_event(const AccessEvent& event,
                                                   std::size_t max_payload_bytes) {
  if (const auto valid = validate_event(event); !valid) {
    return std::unexpected(valid.error());
  }

  const std::size_t limit = clamp_max_payload(max_payload_bytes);
  constexpr std::size_t kFixedPayloadOverhead = 4 + 4 + 4 + 4 + 1 + 4;
  if (limit < kFixedPayloadOverhead) {
    return fail(ErrorKind::kInvalid, "payload length exceeds configured limit");
  }

  std::size_t remaining = limit - kFixedPayloadOverhead;
  for (const std::size_t field_len :
       {event.bucket.tenant.size(), event.bucket.instance.size(), event.bucket_name.size(),
        event.object_name.size(), event.instance.size()}) {
    if (field_len > remaining) {
      return fail(ErrorKind::kInvalid, "payload length exceeds configured limit");
    }
    remaining -= field_len;
  }

  const std::size_t payload_len = limit - remaining;
  std::vector<std::byte> packet;
  packet.reserve(kAccessEventHeaderSize + payload_len);

  for (const std::uint8_t b : kAccessEventMagic) {
    packet.push_back(static_cast<std::byte>(b));
  }
  packet.push_back(static_cast<std::byte>(kAccessEventVersion));
  packet.push_back(static_cast<std::byte>(kAccessEventFlags));
  packet.push_back(std::byte{0x00});
  packet.push_back(std::byte{0x00});
  append_u32_be(packet, static_cast<std::uint32_t>(payload_len));

  append_lp(packet, event.bucket.tenant);
  append_lp(packet, event.bucket.instance);
  append_lp(packet, event.bucket_name);
  append_lp(packet, event.object_name);
  packet.push_back(static_cast<std::byte>(static_cast<std::uint8_t>(event.kind)));
  append_lp(packet, event.instance);
  return packet;
}

Result<AccessEvent> decode_access_event(std::span<const std::byte> data,
                                        std::size_t max_payload_bytes) {
  if (data.size() < kAccessEventHeaderSize) {
    return fail(ErrorKind::kInvalid, "datagram smaller than header size");
  }
  const std::size_t limit = clamp_max_payload(max_payload_bytes);

  for (std::size_t i = 0; i < kAccessEventMagic.size(); ++i) {
    if (std::to_integer<std::uint8_t>(data[i]) != kAccessEventMagic[i]) {
      return fail(ErrorKind::kInvalid, "invalid access event magic");
    }
  }
  if (std::to_integer<std::uint8_t>(data[4]) != kAccessEventVersion) {
    return fail(ErrorKind::kInvalid, "unsupported access event wire version");
  }
  if (std::to_integer<std::uint8_t>(data[5]) != kAccessEventFlags) {
    return fail(ErrorKind::kInvalid, "non-zero reserved flags in access event header");
  }
  if (data[6] != std::byte{0x00} || data[7] != std::byte{0x00}) {
    return fail(ErrorKind::kInvalid, "non-zero reserved bytes in access event header");
  }

  const std::uint32_t payload_len = read_u32_be(data.subspan(8, 4));
  if (payload_len == 0 || static_cast<std::size_t>(payload_len) > limit) {
    return fail(ErrorKind::kInvalid, "access event payload length out of bounds");
  }
  if (data.size() != kAccessEventHeaderSize + static_cast<std::size_t>(payload_len)) {
    return fail(ErrorKind::kInvalid, "access event length does not match declared payload length");
  }

  const std::span<const std::byte> payload = data.subspan(kAccessEventHeaderSize, payload_len);
  std::size_t offset = 0;

  auto tenant = read_lp(payload, offset);
  if (!tenant) {
    return std::unexpected(tenant.error());
  }
  auto bucket_instance = read_lp(payload, offset);
  if (!bucket_instance) {
    return std::unexpected(bucket_instance.error());
  }
  auto bucket_name = read_lp(payload, offset);
  if (!bucket_name) {
    return std::unexpected(bucket_name.error());
  }
  auto object_name = read_lp(payload, offset);
  if (!object_name) {
    return std::unexpected(object_name.error());
  }
  if (payload.size() - offset < 1) {
    return fail(ErrorKind::kInvalid, "truncated kind byte in access event payload");
  }
  const char kind = static_cast<char>(std::to_integer<std::uint8_t>(payload[offset++]));

  auto instance = read_lp(payload, offset);
  if (!instance) {
    return std::unexpected(instance.error());
  }
  if (offset != payload.size()) {
    return fail(ErrorKind::kInvalid, "trailing bytes in access event payload");
  }

  AccessEvent event{
      .bucket = {.tenant = *std::move(tenant), .instance = *std::move(bucket_instance)},
      .bucket_name = *std::move(bucket_name),
      .object_name = *std::move(object_name),
      .kind = kind,
      .instance = *std::move(instance),
  };
  if (const auto valid = validate_event(event); !valid) {
    return std::unexpected(valid.error());
  }
  return event;
}

}  // namespace tiering
