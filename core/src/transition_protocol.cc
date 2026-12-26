// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/transition_protocol.h"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tiering/error.h"
#include "tiering/storage_key.h"
#include "tiering/transition.h"

namespace tiering {
namespace {

constexpr std::size_t kResponseFixedPayloadSize = 40;
constexpr std::uint8_t kAllSnapshotFlags =
    kTransitionSnapshotPresent | kTransitionSnapshotIdTagReal | kTransitionSnapshotIsCurrent;

bool is_printable_ascii_no_space(std::string_view s) noexcept {
  for (const char ch : s) {
    const auto b = static_cast<std::uint8_t>(ch);
    if (b < 0x21 || b > 0x7E) {
      return false;
    }
  }
  return true;
}

bool is_printable_ascii_with_space(std::string_view s) noexcept {
  for (const char ch : s) {
    const auto b = static_cast<std::uint8_t>(ch);
    if (b < 0x20 || b > 0x7E) {
      return false;
    }
  }
  return true;
}

bool contains_nul_or_ff(std::string_view s) noexcept {
  for (const char ch : s) {
    const auto b = static_cast<std::uint8_t>(ch);
    if (b == 0x00 || b == kStorageKeyDelimiter) {
      return true;
    }
  }
  return false;
}

std::uint16_t read_u16_be(std::span<const std::byte> src) noexcept {
  return static_cast<std::uint16_t>(
      (static_cast<std::uint16_t>(std::to_integer<std::uint8_t>(src[0])) << 8) |
      static_cast<std::uint16_t>(std::to_integer<std::uint8_t>(src[1])));
}

std::uint32_t read_u32_be(std::span<const std::byte> src) noexcept {
  return (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(src[0])) << 24) |
         (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(src[1])) << 16) |
         (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(src[2])) << 8) |
         static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(src[3]));
}

std::uint64_t read_u64_be(std::span<const std::byte> src) noexcept {
  std::uint64_t value = 0;
  for (std::size_t i = 0; i < 8; ++i) {
    value = (value << 8) | std::to_integer<std::uint8_t>(src[i]);
  }
  return value;
}

void append_u16_be(std::vector<std::byte>& out, std::uint16_t value) {
  out.push_back(static_cast<std::byte>((value >> 8) & 0xFFU));
  out.push_back(static_cast<std::byte>(value & 0xFFU));
}

void append_u32_be(std::vector<std::byte>& out, std::uint32_t value) {
  out.push_back(static_cast<std::byte>((value >> 24) & 0xFFU));
  out.push_back(static_cast<std::byte>((value >> 16) & 0xFFU));
  out.push_back(static_cast<std::byte>((value >> 8) & 0xFFU));
  out.push_back(static_cast<std::byte>(value & 0xFFU));
}

void append_u64_be(std::vector<std::byte>& out, std::uint64_t value) {
  for (std::size_t shift = 56; shift <= 56; shift -= 8) {
    out.push_back(static_cast<std::byte>((value >> shift) & 0xFFU));
    if (shift == 0) {
      break;
    }
  }
}

void append_header(std::vector<std::byte>& out, std::uint8_t msg_type, std::uint32_t payload_len) {
  for (const std::uint8_t b : kTransitionMagic) {
    out.push_back(static_cast<std::byte>(b));
  }
  out.push_back(static_cast<std::byte>(kTransitionVersion));
  out.push_back(static_cast<std::byte>(msg_type));
  append_u16_be(out, 0);
  append_u32_be(out, payload_len);
}

void append_lp(std::vector<std::byte>& out, std::string_view s) {
  append_u32_be(out, static_cast<std::uint32_t>(s.size()));
  for (const char ch : s) {
    out.push_back(static_cast<std::byte>(static_cast<std::uint8_t>(ch)));
  }
}

Result<std::string> read_lp(std::span<const std::byte> payload, std::size_t& offset) {
  if (payload.size() - offset < 4) {
    return fail(ErrorKind::kInvalid, "insufficient bytes for length prefix");
  }
  const std::uint32_t len = read_u32_be(payload.subspan(offset, 4));
  offset += 4;
  if (static_cast<std::size_t>(len) > payload.size() - offset) {
    return fail(ErrorKind::kInvalid, "length prefix exceeds remaining payload slice");
  }
  std::string out;
  out.reserve(len);
  for (const std::byte b : payload.subspan(offset, len)) {
    out.push_back(static_cast<char>(std::to_integer<std::uint8_t>(b)));
  }
  offset += len;
  return out;
}

Result<void> validate_request(TransitionOp op, const TransitionRequest& req) {
  if (req.job_id.empty() || req.job_id.size() > 128 || !is_printable_ascii_no_space(req.job_id)) {
    return fail(ErrorKind::kInvalid, "invalid job_id");
  }
  if (req.object.bucket.tenant.size() > 256 || contains_nul_or_ff(req.object.bucket.tenant)) {
    return fail(ErrorKind::kInvalid, "invalid tenant");
  }
  if (req.object.bucket.instance.empty() || req.object.bucket.instance.size() > 256 ||
      contains_nul_or_ff(req.object.bucket.instance)) {
    return fail(ErrorKind::kInvalid, "invalid bucket_instance_id");
  }
  if (req.bucket_name.empty() || req.bucket_name.size() > 255 ||
      contains_nul_or_ff(req.bucket_name)) {
    return fail(ErrorKind::kInvalid, "invalid bucket_name");
  }
  if (const auto key_ok = validate_transition_storage_key(req.object.storage_key); !key_ok) {
    return key_ok;
  }

  switch (op) {
    case TransitionOp::kDiscover:
      if (!req.target_storage_class.empty()) {
        return fail(ErrorKind::kInvalid, "discover request target_storage_class must be empty");
      }
      if (req.expected_mtime_ns.has_value() && *req.expected_mtime_ns != 0) {
        return fail(ErrorKind::kInvalid, "discover request must not set expected_mtime_ns");
      }
      return {};
    case TransitionOp::kTransition:
      if (req.target_storage_class.empty() || req.target_storage_class.size() > 128 ||
          !is_printable_ascii_no_space(req.target_storage_class)) {
        return fail(ErrorKind::kInvalid, "transition request has invalid target_storage_class");
      }
      return {};
  }
  return fail(ErrorKind::kInvalid, "unknown transition operation");
}

Result<void> validate_response_strings(std::string_view job_id, std::string_view message) {
  if (!job_id.empty() && (job_id.size() > 128 || !is_printable_ascii_no_space(job_id))) {
    return fail(ErrorKind::kInvalid, "invalid response job_id");
  }
  if (message.size() > 512 || !is_printable_ascii_with_space(message)) {
    return fail(ErrorKind::kInvalid, "invalid response message");
  }
  return {};
}

}  // namespace

bool is_valid_transition_outcome(std::uint8_t raw) noexcept { return raw >= 1 && raw <= 13; }

std::string transition_outcome_name(TransitionOutcome outcome) {
  switch (outcome) {
    case TransitionOutcome::kDiscovered:
      return "DISCOVERED";
    case TransitionOutcome::kCompleted:
      return "COMPLETED";
    case TransitionOutcome::kAlreadyInTarget:
      return "ALREADY_IN_TARGET";
    case TransitionOutcome::kStale:
      return "STALE";
    case TransitionOutcome::kNotFound:
      return "NOT_FOUND";
    case TransitionOutcome::kBusy:
      return "BUSY";
    case TransitionOutcome::kOverloaded:
      return "OVERLOADED";
    case TransitionOutcome::kRetryable:
      return "RETRYABLE";
    case TransitionOutcome::kUnknown:
      return "UNKNOWN";
    case TransitionOutcome::kInvalidRequest:
      return "INVALID_REQUEST";
    case TransitionOutcome::kUnsupported:
      return "UNSUPPORTED";
    case TransitionOutcome::kInternalError:
      return "INTERNAL_ERROR";
    case TransitionOutcome::kShuttingDown:
      return "SHUTTING_DOWN";
  }
  return "INVALID_OUTCOME(" + std::to_string(static_cast<std::uint8_t>(outcome)) + ")";
}

bool is_bucket_not_found(const TransitionResponse& response) noexcept {
  return response.outcome == TransitionOutcome::kNotFound &&
         response.error_code == kErrorCodeNoSuchBucket;
}

Result<std::string> canonical_inflight_key(std::string_view tenant,
                                           std::string_view bucket_instance_id,
                                           std::string_view storage_key) {
  constexpr std::size_t kMaxU32 = std::numeric_limits<std::uint32_t>::max();
  if (tenant.size() > kMaxU32 || bucket_instance_id.size() > kMaxU32 ||
      storage_key.size() > kMaxU32) {
    return fail(ErrorKind::kInvalid, "in-flight key field exceeds uint32 length");
  }
  std::string out;
  out.reserve(12 + tenant.size() + bucket_instance_id.size() + storage_key.size());
  const auto append_field = [&out](std::string_view field) {
    const auto len = static_cast<std::uint32_t>(field.size());
    out.push_back(static_cast<char>((len >> 24) & 0xFFU));
    out.push_back(static_cast<char>((len >> 16) & 0xFFU));
    out.push_back(static_cast<char>((len >> 8) & 0xFFU));
    out.push_back(static_cast<char>(len & 0xFFU));
    out.append(field);
  };
  append_field(tenant);
  append_field(bucket_instance_id);
  append_field(storage_key);
  return out;
}

Result<TransitionHeader> decode_transition_header(std::span<const std::byte> data) {
  if (data.size() < kTransitionHeaderSize) {
    return fail(ErrorKind::kInvalid, "truncated frame");
  }
  for (std::size_t i = 0; i < kTransitionMagic.size(); ++i) {
    if (std::to_integer<std::uint8_t>(data[i]) != kTransitionMagic[i]) {
      return fail(ErrorKind::kInvalid, "invalid magic (expected RGWT)");
    }
  }
  const auto version = std::to_integer<std::uint8_t>(data[4]);
  if (version != kTransitionVersion) {
    return fail(ErrorKind::kInvalid, "invalid wire version");
  }
  const auto msg_type = std::to_integer<std::uint8_t>(data[5]);
  if (msg_type != kTransitionMsgDiscover && msg_type != kTransitionMsgTransition &&
      msg_type != kTransitionMsgResponse) {
    return fail(ErrorKind::kInvalid, "invalid message type");
  }
  if (read_u16_be(data.subspan(6, 2)) != 0) {
    return fail(ErrorKind::kInvalid, "reserved field is non-zero");
  }
  const std::uint32_t payload_len = read_u32_be(data.subspan(8, 4));
  const std::size_t max_payload = (msg_type == kTransitionMsgResponse)
                                      ? kTransitionMaxResponsePayload
                                      : kTransitionMaxRequestPayload;
  if (static_cast<std::size_t>(payload_len) > max_payload) {
    return fail(ErrorKind::kInvalid, "payload exceeds maximum permitted size");
  }
  return TransitionHeader{
      .version = version,
      .msg_type = msg_type,
      .payload_len = payload_len,
  };
}

Result<std::vector<std::byte>> encode_transition_request(TransitionOp op,
                                                         const TransitionRequest& request) {
  if (const auto valid = validate_request(op, request); !valid) {
    return std::unexpected(valid.error());
  }

  constexpr std::size_t kFixedPayloadOverhead = (6 * 4) + 1 + 8;
  std::size_t remaining = kTransitionMaxRequestPayload - kFixedPayloadOverhead;
  for (const std::size_t field_len :
       {request.job_id.size(), request.object.bucket.tenant.size(),
        request.object.bucket.instance.size(), request.bucket_name.size(),
        request.object.storage_key.size(), request.target_storage_class.size()}) {
    if (field_len > remaining) {
      return fail(ErrorKind::kInvalid, "request payload exceeds maximum length");
    }
    remaining -= field_len;
  }

  const std::size_t payload_len = kTransitionMaxRequestPayload - remaining;
  const bool send_expected_mtime =
      op == TransitionOp::kTransition && request.expected_mtime_ns.has_value();
  const std::uint8_t flags = send_expected_mtime ? kTransitionReqFlagHasExpectedMtime : 0;
  const std::uint64_t expected_mtime = send_expected_mtime ? *request.expected_mtime_ns : 0;

  std::vector<std::byte> frame;
  frame.reserve(kTransitionHeaderSize + payload_len);
  append_header(frame, static_cast<std::uint8_t>(op), static_cast<std::uint32_t>(payload_len));
  append_lp(frame, request.job_id);
  append_lp(frame, request.object.bucket.tenant);
  append_lp(frame, request.object.bucket.instance);
  append_lp(frame, request.bucket_name);
  append_lp(frame, request.object.storage_key);
  append_lp(frame, request.target_storage_class);
  frame.push_back(static_cast<std::byte>(flags));
  append_u64_be(frame, expected_mtime);
  return frame;
}

Result<DecodedTransitionRequest> decode_transition_request(std::span<const std::byte> frame) {
  const auto header = decode_transition_header(frame);
  if (!header) {
    return std::unexpected(header.error());
  }
  if (header->msg_type != kTransitionMsgDiscover && header->msg_type != kTransitionMsgTransition) {
    return fail(ErrorKind::kInvalid, "invalid request message type");
  }
  if (frame.size() != kTransitionHeaderSize + static_cast<std::size_t>(header->payload_len)) {
    return fail(ErrorKind::kInvalid, "request frame length mismatch");
  }

  const std::span<const std::byte> payload =
      frame.subspan(kTransitionHeaderSize, header->payload_len);
  std::size_t offset = 0;

  auto job_id = read_lp(payload, offset);
  if (!job_id) {
    return std::unexpected(job_id.error());
  }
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
  auto storage_key = read_lp(payload, offset);
  if (!storage_key) {
    return std::unexpected(storage_key.error());
  }
  auto target_storage_class = read_lp(payload, offset);
  if (!target_storage_class) {
    return std::unexpected(target_storage_class.error());
  }
  if (payload.size() - offset < 9) {
    return fail(ErrorKind::kInvalid, "insufficient bytes for flags and expected_mtime_ns");
  }
  const auto flags = std::to_integer<std::uint8_t>(payload[offset++]);
  const std::uint64_t expected_mtime = read_u64_be(payload.subspan(offset, 8));
  offset += 8;
  if (offset != payload.size()) {
    return fail(ErrorKind::kInvalid, "unexpected trailing bytes inside payload");
  }

  const auto op = static_cast<TransitionOp>(header->msg_type);
  const bool has_expected_mtime = (flags & kTransitionReqFlagHasExpectedMtime) != 0;
  std::optional<std::uint64_t> expected_mtime_opt;
  if (has_expected_mtime) {
    expected_mtime_opt = expected_mtime;
  }

  TransitionRequest req{
      .job_id = *std::move(job_id),
      .object =
          {
              .bucket = {.tenant = *std::move(tenant), .instance = *std::move(bucket_instance)},
              .storage_key = *std::move(storage_key),
          },
      .bucket_name = *std::move(bucket_name),
      .target_storage_class = *std::move(target_storage_class),
      .expected_mtime_ns = expected_mtime_opt,
  };
  if (const auto valid = validate_request(op, req); !valid) {
    return std::unexpected(valid.error());
  }
  if (op == TransitionOp::kDiscover && (has_expected_mtime || expected_mtime != 0)) {
    return fail(ErrorKind::kInvalid, "discover request must not set expected_mtime_ns");
  }
  if ((flags & static_cast<std::uint8_t>(~kTransitionReqFlagHasExpectedMtime)) != 0) {
    return fail(ErrorKind::kInvalid, "reserved request flags set");
  }
  if (!has_expected_mtime && expected_mtime != 0) {
    return fail(ErrorKind::kInvalid, "expected_mtime_ns must be 0 when flag is unset");
  }
  return DecodedTransitionRequest{.op = op, .request = std::move(req)};
}

Result<std::vector<std::byte>> encode_transition_response(const TransitionResponse& response) {
  const auto raw_outcome = static_cast<std::uint8_t>(response.outcome);
  if (!is_valid_transition_outcome(raw_outcome)) {
    return fail(ErrorKind::kInvalid, "invalid response outcome");
  }
  if (const auto valid = validate_response_strings(response.job_id, response.message); !valid) {
    return std::unexpected(valid.error());
  }

  std::uint8_t snapshot_flags = 0;
  std::uint64_t mtime_ns = 0;
  std::uint64_t olh_epoch = 0;
  std::uint64_t size = 0;
  std::string_view storage_class;
  if (response.snapshot.has_value()) {
    const ObjectSnapshot& snap = *response.snapshot;
    snapshot_flags = kTransitionSnapshotPresent;
    if (snap.has_id_tag) {
      snapshot_flags |= kTransitionSnapshotIdTagReal;
    }
    if (snap.is_current) {
      snapshot_flags |= kTransitionSnapshotIsCurrent;
    }
    mtime_ns = snap.mtime_ns;
    olh_epoch = snap.olh_epoch;
    size = snap.size;
    storage_class = snap.storage_class;
  }

  constexpr std::size_t kFixedPayloadOverhead =
      kResponseFixedPayloadSize + (std::size_t{3} * std::size_t{4});
  std::size_t remaining = kTransitionMaxResponsePayload - kFixedPayloadOverhead;
  for (const std::size_t field_len :
       {storage_class.size(), response.job_id.size(), response.message.size()}) {
    if (field_len > remaining) {
      return fail(ErrorKind::kInvalid, "response payload exceeds maximum length");
    }
    remaining -= field_len;
  }

  const std::size_t payload_len = kTransitionMaxResponsePayload - remaining;
  std::vector<std::byte> frame;
  frame.reserve(kTransitionHeaderSize + payload_len);
  append_header(frame, kTransitionMsgResponse, static_cast<std::uint32_t>(payload_len));
  frame.push_back(static_cast<std::byte>(raw_outcome));
  frame.push_back(static_cast<std::byte>(snapshot_flags));
  append_u16_be(frame, 0);
  append_u32_be(frame, std::bit_cast<std::uint32_t>(response.error_code));
  append_u64_be(frame, mtime_ns);
  append_u64_be(frame, olh_epoch);
  append_u64_be(frame, size);
  append_u64_be(frame, response.duration_us);
  append_lp(frame, storage_class);
  append_lp(frame, response.job_id);
  append_lp(frame, response.message);
  return frame;
}

Result<TransitionResponse> decode_transition_response(std::span<const std::byte> frame) {
  const auto header = decode_transition_header(frame);
  if (!header) {
    return std::unexpected(header.error());
  }
  if (header->msg_type != kTransitionMsgResponse) {
    return fail(ErrorKind::kInvalid, "invalid response message type");
  }
  if (frame.size() != kTransitionHeaderSize + static_cast<std::size_t>(header->payload_len)) {
    return fail(ErrorKind::kInvalid, "response frame length mismatch");
  }

  const std::span<const std::byte> payload =
      frame.subspan(kTransitionHeaderSize, header->payload_len);
  if (payload.size() < kResponseFixedPayloadSize) {
    return fail(ErrorKind::kInvalid, "response payload shorter than fixed 40 bytes");
  }

  const auto raw_outcome = std::to_integer<std::uint8_t>(payload[0]);
  if (!is_valid_transition_outcome(raw_outcome)) {
    return fail(ErrorKind::kInvalid, "invalid response outcome code");
  }
  const auto snapshot_flags = std::to_integer<std::uint8_t>(payload[1]);
  if ((snapshot_flags & static_cast<std::uint8_t>(~kAllSnapshotFlags)) != 0) {
    return fail(ErrorKind::kInvalid, "reserved snapshot flags set");
  }
  if (read_u16_be(payload.subspan(2, 2)) != 0) {
    return fail(ErrorKind::kInvalid, "non-zero reserved field in response payload");
  }

  const auto error_code = std::bit_cast<std::int32_t>(read_u32_be(payload.subspan(4, 4)));
  const std::uint64_t mtime_ns = read_u64_be(payload.subspan(8, 8));
  const std::uint64_t olh_epoch = read_u64_be(payload.subspan(16, 8));
  const std::uint64_t size = read_u64_be(payload.subspan(24, 8));
  const std::uint64_t duration_us = read_u64_be(payload.subspan(32, 8));

  std::size_t offset = kResponseFixedPayloadSize;
  auto storage_class = read_lp(payload, offset);
  if (!storage_class) {
    return std::unexpected(storage_class.error());
  }
  auto job_id = read_lp(payload, offset);
  if (!job_id) {
    return std::unexpected(job_id.error());
  }
  auto message = read_lp(payload, offset);
  if (!message) {
    return std::unexpected(message.error());
  }
  if (offset != payload.size()) {
    return fail(ErrorKind::kInvalid, "trailing bytes in response payload");
  }

  if (const auto valid = validate_response_strings(*job_id, *message); !valid) {
    return std::unexpected(valid.error());
  }

  std::optional<ObjectSnapshot> snapshot;
  if ((snapshot_flags & kTransitionSnapshotPresent) == 0) {
    if (mtime_ns != 0 || olh_epoch != 0 || size != 0 || !storage_class->empty()) {
      return fail(ErrorKind::kInvalid,
                  "snapshot fields must be zero/empty when snapshot is absent");
    }
  } else {
    snapshot = ObjectSnapshot{
        .mtime_ns = mtime_ns,
        .olh_epoch = olh_epoch,
        .size = size,
        .storage_class = *std::move(storage_class),
        .has_id_tag = (snapshot_flags & kTransitionSnapshotIdTagReal) != 0,
        .is_current = (snapshot_flags & kTransitionSnapshotIsCurrent) != 0,
    };
  }

  return TransitionResponse{
      .outcome = static_cast<TransitionOutcome>(raw_outcome),
      .error_code = error_code,
      .snapshot = std::move(snapshot),
      .duration_us = duration_us,
      .job_id = *std::move(job_id),
      .message = *std::move(message),
  };
}

}  // namespace tiering
