// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/tiering_state.h"

#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "tiering/error.h"

namespace tiering {
namespace {

std::uint64_t read_u64_be(std::span<const std::byte> src) noexcept {
  std::uint64_t value = 0;
  for (std::size_t i = 0; i < 8; ++i) {
    value = (value << 8) | std::to_integer<std::uint8_t>(src[i]);
  }
  return value;
}

void write_u64_be(std::span<std::byte> dst, std::uint64_t value) noexcept {
  for (std::size_t i = 0; i < 8; ++i) {
    dst[7 - i] = static_cast<std::byte>(value & 0xFFU);
    value >>= 8;
  }
}

Result<void> validate_state(const TieringState& state) {
  if (state.generation < 1) {
    return fail(ErrorKind::kInvalid, "state generation must be at least 1");
  }
  if (std::isnan(state.score) || std::isinf(state.score) || state.score < 0.0) {
    return fail(ErrorKind::kInvalid, "state score must be finite and non-negative");
  }
  if (state.last_eval_day < 0) {
    return fail(ErrorKind::kInvalid, "state last_eval_day must be non-negative");
  }
  if (state.next_eval_day != -1 && state.next_eval_day <= state.last_eval_day) {
    return fail(ErrorKind::kInvalid,
                "state next_eval_day must be -1 or greater than last_eval_day");
  }
  if (state.last_cnt < 0) {
    return fail(ErrorKind::kInvalid, "state last_cnt must be non-negative");
  }
  if (state.deleted && state.pending.has_value()) {
    return fail(ErrorKind::kInvalid, "state cannot be both deleted and pending");
  }
  if (state.deleted) {
    if (state.score != 0.0 || state.next_eval_day == -1) {
      return fail(ErrorKind::kInvalid, "deleted state must have zero score and a scheduled GC day");
    }
  }
  if (state.pending.has_value()) {
    if (state.next_eval_day != -1) {
      return fail(ErrorKind::kInvalid, "pending state must have next_eval_day == -1");
    }
    const PendingTransition& pending = *state.pending;
    if (pending.target.empty() || pending.target.size() > 128) {
      return fail(ErrorKind::kInvalid, "pending target length must be in [1, 128]");
    }
    for (const char ch : pending.target) {
      const auto b = static_cast<std::uint8_t>(ch);
      if (b < 0x21 || b > 0x7E) {
        return fail(ErrorKind::kInvalid, "pending target must be printable ASCII without spaces");
      }
    }
    if (pending.job_id.size() != 16) {
      return fail(ErrorKind::kInvalid, "pending job_id must be 16 lowercase hex characters");
    }
    for (const char ch : pending.job_id) {
      const bool is_hex = (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
      if (!is_hex) {
        return fail(ErrorKind::kInvalid, "pending job_id must be 16 lowercase hex characters");
      }
    }
  }
  return {};
}

}  // namespace

Result<std::vector<std::byte>> encode_tiering_state(const TieringState& state) {
  if (const auto valid = validate_state(state); !valid) {
    return std::unexpected(valid.error());
  }

  std::uint8_t flags = 0;
  if (state.deleted) {
    flags |= kStateFlagDeleted;
  }
  if (state.pending.has_value()) {
    flags |= kStateFlagPending;
  }

  std::size_t total_len = kStateBaseLength;
  if (state.pending.has_value()) {
    total_len = 70 + state.pending->target.size();
  }

  std::vector<std::byte> buf(total_len, std::byte{0x00});
  const std::span<std::byte> out(buf);
  out[0] = static_cast<std::byte>(kStateFormatVersion);
  out[1] = static_cast<std::byte>(flags);
  out[2] = std::byte{0x00};
  out[3] = std::byte{0x00};

  write_u64_be(out.subspan(4, 8), state.generation);
  const std::uint64_t score_bits =
      (state.score == 0.0) ? std::uint64_t{0} : std::bit_cast<std::uint64_t>(state.score);
  write_u64_be(out.subspan(12, 8), score_bits);
  write_u64_be(out.subspan(20, 8), std::bit_cast<std::uint64_t>(state.last_eval_day));
  write_u64_be(out.subspan(28, 8), std::bit_cast<std::uint64_t>(state.next_eval_day));
  write_u64_be(out.subspan(36, 8), std::bit_cast<std::uint64_t>(state.last_cnt));

  if (state.pending.has_value()) {
    const PendingTransition& pending = *state.pending;
    write_u64_be(out.subspan(44, 8), pending.lease_until_unix_ms);
    out[52] = static_cast<std::byte>(static_cast<std::uint8_t>(pending.target.size()));
    for (std::size_t i = 0; i < pending.target.size(); ++i) {
      out[53 + i] = static_cast<std::byte>(static_cast<std::uint8_t>(pending.target[i]));
    }
    const std::size_t job_offset = 53 + pending.target.size();
    out[job_offset] = std::byte{16};
    for (std::size_t i = 0; i < 16; ++i) {
      out[job_offset + 1 + i] =
          static_cast<std::byte>(static_cast<std::uint8_t>(pending.job_id[i]));
    }
  }

  return buf;
}

Result<TieringState> decode_tiering_state(std::span<const std::byte> data) {
  if (data.size() < kStateBaseLength) {
    return fail(ErrorKind::kInvalid, "tiering state shorter than 44 bytes");
  }
  if (std::to_integer<std::uint8_t>(data[0]) != kStateFormatVersion) {
    return fail(ErrorKind::kInvalid, "unsupported tiering state version");
  }

  const auto flags = std::to_integer<std::uint8_t>(data[1]);
  if ((flags & 0xFCU) != 0) {
    return fail(ErrorKind::kInvalid, "reserved flags set in tiering state");
  }
  const bool is_deleted = (flags & kStateFlagDeleted) != 0;
  const bool is_pending = (flags & kStateFlagPending) != 0;
  if (is_deleted && is_pending) {
    return fail(ErrorKind::kInvalid, "tiering state cannot be both deleted and pending");
  }
  if (data[2] != std::byte{0x00} || data[3] != std::byte{0x00}) {
    return fail(ErrorKind::kInvalid, "non-zero reserved bytes in tiering state");
  }
  if (!is_pending && data.size() != kStateBaseLength) {
    return fail(ErrorKind::kInvalid, "unexpected trailing bytes in non-pending tiering state");
  }

  const std::uint64_t generation = read_u64_be(data.subspan(4, 8));
  double score = std::bit_cast<double>(read_u64_be(data.subspan(12, 8)));
  if (score == 0.0) {
    score = 0.0;  // Normalize -0.0 to +0.0.
  }
  const auto last_eval_day = std::bit_cast<std::int64_t>(read_u64_be(data.subspan(20, 8)));
  const auto next_eval_day = std::bit_cast<std::int64_t>(read_u64_be(data.subspan(28, 8)));
  const auto last_cnt = std::bit_cast<std::int64_t>(read_u64_be(data.subspan(36, 8)));

  std::optional<PendingTransition> pending;
  if (is_pending) {
    if (data.size() < 53) {
      return fail(ErrorKind::kInvalid, "truncated pending tiering state");
    }
    const std::uint64_t lease = read_u64_be(data.subspan(44, 8));
    const std::size_t target_len = std::to_integer<std::uint8_t>(data[52]);
    if (target_len < 1 || target_len > 128) {
      return fail(ErrorKind::kInvalid, "pending target length out of bounds");
    }
    const std::size_t expected_total = 70 + target_len;
    if (data.size() != expected_total) {
      return fail(ErrorKind::kInvalid, "pending tiering state length mismatch");
    }
    std::string target;
    target.reserve(target_len);
    for (const std::byte b : data.subspan(53, target_len)) {
      target.push_back(static_cast<char>(std::to_integer<std::uint8_t>(b)));
    }
    const std::size_t job_offset = 53 + target_len;
    const std::size_t job_len = std::to_integer<std::uint8_t>(data[job_offset]);
    if (job_len != 16) {
      return fail(ErrorKind::kInvalid, "pending job_id length must be 16");
    }
    std::string job_id;
    job_id.reserve(16);
    for (const std::byte b : data.subspan(job_offset + 1, 16)) {
      job_id.push_back(static_cast<char>(std::to_integer<std::uint8_t>(b)));
    }
    pending = PendingTransition{
        .lease_until_unix_ms = lease,
        .target = std::move(target),
        .job_id = std::move(job_id),
    };
  }

  TieringState state{
      .generation = generation,
      .score = score,
      .last_eval_day = last_eval_day,
      .next_eval_day = next_eval_day,
      .last_cnt = last_cnt,
      .deleted = is_deleted,
      .pending = std::move(pending),
  };
  if (const auto valid = validate_state(state); !valid) {
    return std::unexpected(valid.error());
  }
  return state;
}

}  // namespace tiering
