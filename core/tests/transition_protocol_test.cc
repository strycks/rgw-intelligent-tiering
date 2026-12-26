// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/transition_protocol.h"

#include <gtest/gtest.h>

#include <bit>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "test_helpers.h"
#include "tiering/error.h"
#include "tiering/storage_key.h"
#include "tiering/transition.h"

namespace tiering {
namespace {

constexpr std::string_view kGoldenTransitionReqHex =
    "524757540102000000000038000000056a6f622d310000000000000003622e3100000002626b00000009"
    "7265706f7274ff563100000004434f4c440118d486e0e701ca4a";
constexpr std::string_view kGoldenDiscoverReqHex =
    "524757540101000000000046000000056a6f622d320000000774656e616e74310000000a7a6f6e652e31"
    "32332e3400000004646f63730000000b74c3a0692d6c69e1bb877500000000000000000000000000";
constexpr std::string_view kGoldenCompletedRespHex =
    "52475754018100000000003d020700000000000018d486e0e701ca4a0000000000000000000000000010"
    "000000000000002625a000000004434f4c44000000056a6f622d3100000000";
constexpr std::string_view kGoldenStaleRespHex =
    "52475754018100000000004e04030000ffffff8318d486e40ae47f620000000000000000000000000000"
    "100000000000000004b0000000085354414e44415244000000056a6f622d310000000d6d74696d65206368616e6765"
    "64";

std::uint8_t hex_nibble(char ch) {
  if (ch >= '0' && ch <= '9') {
    return static_cast<std::uint8_t>(ch - '0');
  }
  if (ch >= 'a' && ch <= 'f') {
    return static_cast<std::uint8_t>(10 + (ch - 'a'));
  }
  ADD_FAILURE() << "invalid hex char: " << ch;
  return 0;
}

std::vector<std::byte> from_hex(std::string_view hex) {
  std::vector<std::byte> out;
  out.reserve(hex.size() / 2);
  for (std::size_t i = 0; i + 1 < hex.size(); i += 2) {
    out.push_back(static_cast<std::byte>((hex_nibble(hex[i]) << 4) | hex_nibble(hex[i + 1])));
  }
  return out;
}

std::string to_hex(std::span<const std::byte> bytes) {
  constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(bytes.size() * 2);
  for (const std::byte b : bytes) {
    const auto v = std::to_integer<std::uint8_t>(b);
    out.push_back(kHex[v >> 4]);
    out.push_back(kHex[v & 0x0F]);
  }
  return out;
}

template <typename DecodeFn, typename EncodeFn>
void check_truncations_and_mutations(std::string_view hex, DecodeFn decode, EncodeFn encode) {
  const std::vector<std::byte> golden = from_hex(hex);
  for (std::size_t len = 0; len < golden.size(); ++len) {
    EXPECT_FALSE(decode(std::span<const std::byte>(golden.data(), len)).has_value())
        << "truncated len=" << len;
  }
  for (std::size_t i = 0; i < golden.size(); ++i) {
    for (int bit = 0; bit < 8; ++bit) {
      std::vector<std::byte> mutated = golden;
      mutated[i] ^= static_cast<std::byte>(1U << bit);
      const auto decoded = decode(mutated);
      if (decoded.has_value()) {
        const auto reencoded = encode(*decoded);
        ASSERT_TRUE(reencoded.has_value());
        EXPECT_EQ(*reencoded, mutated) << "byte=" << i << " bit=" << bit;
      }
    }
    std::vector<std::byte> inverted = golden;
    inverted[i] ^= std::byte{0xFF};
    const auto decoded = decode(inverted);
    if (decoded.has_value()) {
      const auto reencoded = encode(*decoded);
      ASSERT_TRUE(reencoded.has_value());
      EXPECT_EQ(*reencoded, inverted) << "inverted byte=" << i;
    }
  }
}

TEST(TransitionProtocol, RoundTripsGoldenRequestAndResponseVectors) {
  // Transition request.
  const auto key1 = build_transition_storage_key("report", "V1");
  ASSERT_TRUE(key1.has_value());
  const TransitionRequest req1{
      .job_id = "job-1",
      .object = {.bucket = {.tenant = "", .instance = "b.1"}, .storage_key = *key1},
      .bucket_name = "bk",
      .target_storage_class = "COLD",
      .expected_mtime_ns = 1789203252479380042ULL,
  };
  const auto enc1 = encode_transition_request(TransitionOp::kTransition, req1);
  ASSERT_TRUE(enc1.has_value());
  EXPECT_EQ(to_hex(*enc1), kGoldenTransitionReqHex);
  const auto dec1 = decode_transition_request(*enc1);
  ASSERT_TRUE(dec1.has_value());
  EXPECT_EQ(dec1->op, TransitionOp::kTransition);
  EXPECT_EQ(dec1->request, req1);

  // Discover request.
  const auto key2 = build_transition_storage_key("tài-liệu", "");
  ASSERT_TRUE(key2.has_value());
  const TransitionRequest req2{
      .job_id = "job-2",
      .object = {.bucket = {.tenant = "tenant1", .instance = "zone.123.4"}, .storage_key = *key2},
      .bucket_name = "docs",
      .target_storage_class = "",
      .expected_mtime_ns = std::nullopt,
  };
  const auto enc2 = encode_transition_request(TransitionOp::kDiscover, req2);
  ASSERT_TRUE(enc2.has_value());
  EXPECT_EQ(to_hex(*enc2), kGoldenDiscoverReqHex);
  const auto dec2 = decode_transition_request(*enc2);
  ASSERT_TRUE(dec2.has_value());
  EXPECT_EQ(dec2->op, TransitionOp::kDiscover);
  EXPECT_EQ(dec2->request, req2);

  // Completed response.
  const auto resp1 = decode_transition_response(from_hex(kGoldenCompletedRespHex));
  ASSERT_TRUE(resp1.has_value());
  EXPECT_EQ(resp1->outcome, TransitionOutcome::kCompleted);
  EXPECT_EQ(resp1->error_code, 0);
  const ObjectSnapshot expected_snap1{
      .mtime_ns = 1789203252479380042ULL,
      .olh_epoch = 0U,
      .size = 1048576ULL,
      .storage_class = "COLD",
      .has_id_tag = true,
      .is_current = true,
  };
  EXPECT_EQ(resp1->snapshot, expected_snap1);
  EXPECT_EQ(resp1->duration_us, 2500000ULL);
  EXPECT_EQ(resp1->job_id, "job-1");
  EXPECT_TRUE(resp1->message.empty());
  EXPECT_EQ(to_hex(encode_transition_response(*resp1).value()), kGoldenCompletedRespHex);

  // Stale response.
  const auto resp2 = decode_transition_response(from_hex(kGoldenStaleRespHex));
  ASSERT_TRUE(resp2.has_value());
  EXPECT_EQ(resp2->outcome, TransitionOutcome::kStale);
  EXPECT_EQ(resp2->error_code, -125);
  const ObjectSnapshot expected_snap2{
      .mtime_ns = 1789203265966341986ULL,
      .olh_epoch = 0U,
      .size = 4096ULL,
      .storage_class = "STANDARD",
      .has_id_tag = true,
      .is_current = false,
  };
  EXPECT_EQ(resp2->snapshot, expected_snap2);
  EXPECT_EQ(resp2->duration_us, 1200ULL);
  EXPECT_EQ(resp2->job_id, "job-1");
  EXPECT_EQ(resp2->message, "mtime changed");
  EXPECT_EQ(to_hex(encode_transition_response(*resp2).value()), kGoldenStaleRespHex);
}

TEST(TransitionProtocol, RejectsInvalidRequests) {
  const auto valid_key = build_transition_storage_key("obj", "");
  ASSERT_TRUE(valid_key.has_value());
  const TransitionRequest base{
      .job_id = "job-1",
      .object = {.bucket = {.tenant = "t1", .instance = "b.1"}, .storage_key = *valid_key},
      .bucket_name = "bk",
      .target_storage_class = "COLD",
      .expected_mtime_ns = std::nullopt,
  };

  auto bad = base;
  bad.job_id = "";
  expect_invalid(encode_transition_request(TransitionOp::kTransition, bad));

  bad = base;
  bad.job_id = "job 1";
  expect_invalid(encode_transition_request(TransitionOp::kTransition, bad));

  bad = base;
  bad.job_id = std::string("job\x7f", 4);
  expect_invalid(encode_transition_request(TransitionOp::kTransition, bad));

  bad = base;
  bad.job_id = std::string(129, 'x');
  expect_invalid(encode_transition_request(TransitionOp::kTransition, bad));

  bad = base;
  bad.object.bucket.instance = "";
  expect_invalid(encode_transition_request(TransitionOp::kTransition, bad));

  bad = base;
  bad.object.bucket.tenant = std::string("t\0enant", 7);
  expect_invalid(encode_transition_request(TransitionOp::kTransition, bad));

  bad = base;
  bad.bucket_name =
      "b\xff"
      "k";
  expect_invalid(encode_transition_request(TransitionOp::kTransition, bad));

  bad = base;
  bad.target_storage_class = "COLD";
  expect_invalid(encode_transition_request(TransitionOp::kDiscover, bad));

  bad = base;
  bad.target_storage_class = "";
  bad.expected_mtime_ns = 12345ULL;
  expect_invalid(encode_transition_request(TransitionOp::kDiscover, bad));

  bad.expected_mtime_ns = 0ULL;
  const auto discover_zero = encode_transition_request(TransitionOp::kDiscover, bad);
  ASSERT_TRUE(discover_zero.has_value());
  EXPECT_EQ(to_hex(*discover_zero).substr(to_hex(*discover_zero).size() - 18),
            "000000000000000000");
  auto discover_absent = bad;
  discover_absent.expected_mtime_ns = std::nullopt;
  const auto discover_absent_frame =
      encode_transition_request(TransitionOp::kDiscover, discover_absent);
  ASSERT_TRUE(discover_absent_frame.has_value());
  EXPECT_EQ(*discover_zero, *discover_absent_frame);

  // Discover frame with HAS_EXPECTED_MTIME flag set must be rejected even when value is 0.
  auto discover_with_flag = *discover_zero;
  discover_with_flag[discover_with_flag.size() - 9] =
      static_cast<std::byte>(kTransitionReqFlagHasExpectedMtime);
  expect_invalid(decode_transition_request(discover_with_flag));

  bad = base;
  bad.target_storage_class = "";
  expect_invalid(encode_transition_request(TransitionOp::kTransition, bad));

  // Transition request distinguishes absent expected_mtime_ns from 0.
  auto transition_absent = base;
  transition_absent.expected_mtime_ns = std::nullopt;
  const auto transition_absent_frame =
      encode_transition_request(TransitionOp::kTransition, transition_absent);
  ASSERT_TRUE(transition_absent_frame.has_value());
  EXPECT_EQ(decode_transition_request(*transition_absent_frame).value().request.expected_mtime_ns,
            std::nullopt);

  auto transition_zero = base;
  transition_zero.expected_mtime_ns = 0ULL;
  const auto transition_zero_frame =
      encode_transition_request(TransitionOp::kTransition, transition_zero);
  ASSERT_TRUE(transition_zero_frame.has_value());
  EXPECT_NE(*transition_absent_frame, *transition_zero_frame);
  const auto decoded_transition_zero = decode_transition_request(*transition_zero_frame);
  ASSERT_TRUE(decoded_transition_zero.has_value());
  EXPECT_EQ(decoded_transition_zero->request.expected_mtime_ns, std::optional<std::uint64_t>{0ULL});

  // Reserved request flag bit 1 set must be rejected.
  auto bad_flag = *transition_absent_frame;
  bad_flag[bad_flag.size() - 9] = std::byte{0x02};
  expect_invalid(decode_transition_request(bad_flag));

  // Expected mtime flag unset with non-zero expected_mtime_ns must be rejected.
  auto nonzero_without_flag = *transition_absent_frame;
  nonzero_without_flag[nonzero_without_flag.size() - 1] = std::byte{0x01};
  expect_invalid(decode_transition_request(nonzero_without_flag));

  // Bad magic (RGWA), unsupported version (0x02), and response msg_type (0x81) on request.
  auto bad_magic = from_hex(kGoldenTransitionReqHex);
  bad_magic[3] = std::byte{'A'};
  expect_invalid(decode_transition_request(bad_magic));

  auto bad_version = from_hex(kGoldenTransitionReqHex);
  bad_version[4] = std::byte{0x02};
  expect_invalid(decode_transition_request(bad_version));

  auto response_type_as_request = from_hex(kGoldenTransitionReqHex);
  response_type_as_request[5] = static_cast<std::byte>(kTransitionMsgResponse);
  expect_invalid(decode_transition_request(response_type_as_request));

  // Trailing byte on request frame.
  auto trailing = from_hex(kGoldenTransitionReqHex);
  trailing.push_back(std::byte{0xEE});
  expect_invalid(decode_transition_request(trailing));
}

TEST(TransitionProtocol, RejectsInvalidResponsesAndAbsentSnapshotFields) {
  const std::vector<std::byte> frame = from_hex(kGoldenCompletedRespHex);

  auto bad = frame;
  bad[12] = std::byte{0};
  expect_invalid(decode_transition_response(bad));

  bad[12] = std::byte{14};
  expect_invalid(decode_transition_response(bad));

  bad = frame;
  bad[13] = std::byte{0x08};
  expect_invalid(decode_transition_response(bad));

  expect_invalid(
      decode_transition_response(std::span<const std::byte>(frame.data(), frame.size() - 5)));

  bad = frame;
  bad.push_back(std::byte{0xEE});
  expect_invalid(decode_transition_response(bad));

  const TransitionResponse absent{
      .outcome = TransitionOutcome::kOverloaded,
      .error_code = -11,
      .snapshot = std::nullopt,
      .duration_us = 10,
      .job_id = "",
      .message = "busy",
  };
  auto invalid_outcome = absent;
  invalid_outcome.outcome = std::bit_cast<TransitionOutcome>(std::uint8_t{0});
  expect_invalid(encode_transition_response(invalid_outcome));
  invalid_outcome.outcome = std::bit_cast<TransitionOutcome>(std::uint8_t{14});
  expect_invalid(encode_transition_response(invalid_outcome));
  const auto absent_frame = encode_transition_response(absent);
  ASSERT_TRUE(absent_frame.has_value());
  EXPECT_EQ(decode_transition_response(*absent_frame).value(), absent);

  // When SNAPSHOT_PRESENT is 0, ID_TAG_REAL and IS_CURRENT are ignored and snapshot is empty.
  for (const std::uint8_t flags :
       {kTransitionSnapshotIdTagReal, kTransitionSnapshotIsCurrent,
        static_cast<std::uint8_t>(kTransitionSnapshotIdTagReal | kTransitionSnapshotIsCurrent)}) {
    bad = *absent_frame;
    bad[13] = static_cast<std::byte>(flags);
    const auto decoded = decode_transition_response(bad);
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(*decoded, absent);
  }

  // Non-zero snapshot fields or non-empty storage_class are still rejected without
  // SNAPSHOT_PRESENT.
  bad = *absent_frame;
  bad[27] = std::byte{1};  // Non-zero mtime_ns.
  expect_invalid(decode_transition_response(bad));

  bad = *absent_frame;
  bad[35] = std::byte{1};  // Non-zero olh_epoch.
  expect_invalid(decode_transition_response(bad));

  bad = *absent_frame;
  bad[43] = std::byte{1};  // Non-zero size.
  expect_invalid(decode_transition_response(bad));

  const TransitionResponse with_sc{
      .outcome = TransitionOutcome::kOverloaded,
      .error_code = -11,
      .snapshot =
          ObjectSnapshot{
              .mtime_ns = 0,
              .olh_epoch = 0,
              .size = 0,
              .storage_class = "COLD",
              .has_id_tag = false,
              .is_current = false,
          },
      .duration_us = 10,
      .job_id = "",
      .message = "busy",
  };
  const auto with_sc_frame = encode_transition_response(with_sc);
  ASSERT_TRUE(with_sc_frame.has_value());
  bad = *with_sc_frame;
  bad[13] = std::byte{0};  // Clear SNAPSHOT_PRESENT while leaving storage_class non-empty.
  expect_invalid(decode_transition_response(bad));
}

TEST(TransitionProtocol, EnforcesPayloadLimitsInHeaderDecoderAndFormatsUnknownOutcome) {
  const auto make_header = [](std::uint8_t msg_type, std::uint32_t payload_len) {
    return std::vector<std::byte>{
        std::byte{'R'},
        std::byte{'G'},
        std::byte{'W'},
        std::byte{'T'},
        static_cast<std::byte>(kTransitionVersion),
        static_cast<std::byte>(msg_type),
        std::byte{0},
        std::byte{0},
        static_cast<std::byte>((payload_len >> 24) & 0xFFU),
        static_cast<std::byte>((payload_len >> 16) & 0xFFU),
        static_cast<std::byte>((payload_len >> 8) & 0xFFU),
        static_cast<std::byte>(payload_len & 0xFFU),
    };
  };

  EXPECT_TRUE(
      decode_transition_header(make_header(kTransitionMsgDiscover, kTransitionMaxRequestPayload))
          .has_value());
  expect_invalid(decode_transition_header(
      make_header(kTransitionMsgTransition, kTransitionMaxRequestPayload + 1)));

  EXPECT_TRUE(
      decode_transition_header(make_header(kTransitionMsgResponse, kTransitionMaxResponsePayload))
          .has_value());
  expect_invalid(decode_transition_header(
      make_header(kTransitionMsgResponse, kTransitionMaxResponsePayload + 1)));

  EXPECT_EQ(transition_outcome_name(TransitionOutcome::kCompleted), "COMPLETED");
  EXPECT_EQ(transition_outcome_name(std::bit_cast<TransitionOutcome>(std::uint8_t{0})),
            "INVALID_OUTCOME(0)");
  EXPECT_EQ(transition_outcome_name(std::bit_cast<TransitionOutcome>(std::uint8_t{42})),
            "INVALID_OUTCOME(42)");
}

TEST(TransitionProtocol, DistinguishesBucketNotFoundAndFormatsInflightKey) {
  EXPECT_EQ(kErrorCodeNoSuchBucket, -2002);
  const auto make_response = [](TransitionOutcome outcome, std::int32_t error_code) {
    return TransitionResponse{
        .outcome = outcome,
        .error_code = error_code,
        .snapshot = std::nullopt,
        .duration_us = 0,
        .job_id = "",
        .message = "",
    };
  };
  EXPECT_TRUE(is_bucket_not_found(make_response(TransitionOutcome::kNotFound, -2002)));
  EXPECT_FALSE(is_bucket_not_found(make_response(TransitionOutcome::kNotFound, -2)));
  EXPECT_FALSE(is_bucket_not_found(make_response(TransitionOutcome::kDiscovered, -2002)));
  EXPECT_FALSE(is_bucket_not_found(make_response(TransitionOutcome::kUnknown, -2002)));

  const auto key_a = canonical_inflight_key("t", "b.1", "k");
  const auto key_b = canonical_inflight_key("t.b", "1", "k");
  ASSERT_TRUE(key_a.has_value());
  ASSERT_TRUE(key_b.has_value());
  EXPECT_NE(*key_a, *key_b);
  EXPECT_EQ(*key_a, std::string("\x00\x00\x00\x01t\x00\x00\x00\x03"
                                "b.1\x00\x00\x00\x01k",
                                17));
}

TEST(TransitionProtocol, SurvivesEveryTruncationAndSingleByteMutationOfGoldenFrames) {
  const auto encode_req = [](const DecodedTransitionRequest& decoded) {
    return encode_transition_request(decoded.op, decoded.request);
  };
  check_truncations_and_mutations(kGoldenTransitionReqHex, decode_transition_request, encode_req);
  check_truncations_and_mutations(kGoldenDiscoverReqHex, decode_transition_request, encode_req);
  check_truncations_and_mutations(kGoldenCompletedRespHex, decode_transition_response,
                                  encode_transition_response);
  check_truncations_and_mutations(kGoldenStaleRespHex, decode_transition_response,
                                  encode_transition_response);
}

TEST(TransitionProtocol, RejectsMalformedFramesWithExactReasonsAndOrder) {
  const auto append_u16 = [](std::vector<std::byte>& out, std::uint16_t value) {
    out.push_back(static_cast<std::byte>((value >> 8) & 0xFFU));
    out.push_back(static_cast<std::byte>(value & 0xFFU));
  };
  const auto append_u32 = [](std::vector<std::byte>& out, std::uint32_t value) {
    out.push_back(static_cast<std::byte>((value >> 24) & 0xFFU));
    out.push_back(static_cast<std::byte>((value >> 16) & 0xFFU));
    out.push_back(static_cast<std::byte>((value >> 8) & 0xFFU));
    out.push_back(static_cast<std::byte>(value & 0xFFU));
  };
  const auto append_u64 = [](std::vector<std::byte>& out, std::uint64_t value) {
    for (std::size_t shift = 56; shift <= 56; shift -= 8) {
      out.push_back(static_cast<std::byte>((value >> shift) & 0xFFU));
      if (shift == 0) {
        break;
      }
    }
  };
  const auto append_lp = [&append_u32](std::vector<std::byte>& out, std::string_view s) {
    append_u32(out, static_cast<std::uint32_t>(s.size()));
    for (const char ch : s) {
      out.push_back(static_cast<std::byte>(static_cast<std::uint8_t>(ch)));
    }
  };
  const auto make_frame = [&](std::uint8_t msg_type, std::span<const std::byte> payload,
                              std::uint16_t reserved = 0, std::uint8_t version = kTransitionVersion,
                              std::string_view magic = "RGWT",
                              std::optional<std::uint32_t> payload_len_override = std::nullopt) {
    std::vector<std::byte> frame;
    frame.reserve(kTransitionHeaderSize + payload.size());
    for (const char ch : magic) {
      frame.push_back(static_cast<std::byte>(static_cast<std::uint8_t>(ch)));
    }
    frame.push_back(static_cast<std::byte>(version));
    frame.push_back(static_cast<std::byte>(msg_type));
    append_u16(frame, reserved);
    append_u32(frame, payload_len_override.value_or(static_cast<std::uint32_t>(payload.size())));
    frame.insert(frame.end(), payload.begin(), payload.end());
    return frame;
  };
  const auto make_payload = [&](std::string_view job_id, std::string_view tenant,
                                std::string_view bucket_instance, std::string_view bucket_name,
                                std::string_view storage_key, std::string_view target_class,
                                std::uint8_t flags = 0, std::uint64_t expected_mtime = 0) {
    std::vector<std::byte> payload;
    append_lp(payload, job_id);
    append_lp(payload, tenant);
    append_lp(payload, bucket_instance);
    append_lp(payload, bucket_name);
    append_lp(payload, storage_key);
    append_lp(payload, target_class);
    payload.push_back(static_cast<std::byte>(flags));
    append_u64(payload, expected_mtime);
    return payload;
  };

  // Explicit header rejections for non-zero reserved field and message type 0x03.
  const std::vector<std::byte> empty_payload;
  const auto reserved_hdr = make_frame(kTransitionMsgDiscover, empty_payload, 0x0001);
  const auto reserved_res = decode_transition_header(reserved_hdr);
  ASSERT_FALSE(reserved_res.has_value());
  EXPECT_EQ(reserved_res.error().message, "reserved field is non-zero");

  const auto bad_type_hdr = make_frame(0x03, empty_payload);
  const auto bad_type_res = decode_transition_header(bad_type_hdr);
  ASSERT_FALSE(bad_type_res.has_value());
  EXPECT_EQ(bad_type_res.error().message, "invalid message type");

  // Explicit length prefix larger than the remaining payload slice.
  std::vector<std::byte> lp_overflow_payload;
  append_u32(lp_overflow_payload, 100);
  lp_overflow_payload.push_back(std::byte{'x'});
  const auto lp_overflow_frame = make_frame(kTransitionMsgTransition, lp_overflow_payload);
  const auto lp_overflow_res = decode_transition_request(lp_overflow_frame);
  ASSERT_FALSE(lp_overflow_res.has_value());
  EXPECT_EQ(lp_overflow_res.error().message, "length prefix exceeds remaining payload slice");

  // Truncated length prefix payload (< 4 bytes left for LP).
  const std::vector<std::byte> truncated_lp_payload = {std::byte{0}, std::byte{0}};

  // Missing flags/mtime bytes after 6 valid length-prefixed strings.
  std::vector<std::byte> missing_tail_payload;
  append_lp(missing_tail_payload, "job-1");
  append_lp(missing_tail_payload, "t1");
  append_lp(missing_tail_payload, "b.1");
  append_lp(missing_tail_payload, "bk");
  append_lp(missing_tail_payload, "obj");
  append_lp(missing_tail_payload, "COLD");
  missing_tail_payload.push_back(std::byte{0});

  // Trailing bytes inside the payload (included in header payload_len).
  auto inner_trailing_payload = make_payload("job-1", "t1", "b.1", "bk", "obj", "COLD");
  inner_trailing_payload.push_back(std::byte{0xEE});

  const std::string long_valid_key(kMaxTransitionStorageKeyLength + 1, 'a');
  const std::string long_invalid_utf8_key =
      std::string(kMaxTransitionStorageKeyLength, 'a') + "\xc3\x28";

  struct Case {
    std::string_view name;
    std::vector<std::byte> frame;
    std::string_view expected;
  };

  const std::vector<Case> cases = {
      // Header reasons.
      {.name = "header_truncated",
       .frame = {std::byte{'R'}, std::byte{'G'}, std::byte{'W'}, std::byte{'T'}},
       .expected = "truncated frame"},
      {.name = "header_bad_magic",
       .frame = make_frame(kTransitionMsgDiscover, empty_payload, 0, kTransitionVersion, "RGWA"),
       .expected = "invalid magic (expected RGWT)"},
      {.name = "header_bad_version",
       .frame = make_frame(kTransitionMsgDiscover, empty_payload, 0, 0x02),
       .expected = "invalid wire version"},
      {.name = "header_bad_msg_type_03",
       .frame = make_frame(0x03, empty_payload),
       .expected = "invalid message type"},
      {.name = "header_reserved_nonzero",
       .frame = make_frame(kTransitionMsgDiscover, empty_payload, 0x0001),
       .expected = "reserved field is non-zero"},
      {.name = "header_payload_too_large",
       .frame = make_frame(kTransitionMsgTransition, empty_payload, 0, kTransitionVersion, "RGWT",
                           kTransitionMaxRequestPayload + 1),
       .expected = "payload exceeds maximum permitted size"},
      {.name = "header_response_msg_type_as_request",
       .frame = make_frame(kTransitionMsgResponse, empty_payload),
       .expected = "invalid request message type"},

      // Request payload framing reasons.
      {.name = "payload_truncated_lp",
       .frame = make_frame(kTransitionMsgTransition, truncated_lp_payload),
       .expected = "insufficient bytes for length prefix"},
      {.name = "payload_lp_overflow",
       .frame = make_frame(kTransitionMsgTransition, lp_overflow_payload),
       .expected = "length prefix exceeds remaining payload slice"},
      {.name = "payload_missing_flags_and_mtime",
       .frame = make_frame(kTransitionMsgTransition, missing_tail_payload),
       .expected = "insufficient bytes for flags and expected_mtime_ns"},
      {.name = "payload_inner_trailing_bytes",
       .frame = make_frame(kTransitionMsgTransition, inner_trailing_payload),
       .expected = "unexpected trailing bytes inside payload"},

      // Request field reasons.
      {.name = "empty_job_id",
       .frame =
           make_frame(kTransitionMsgTransition, make_payload("", "t1", "b.1", "bk", "obj", "COLD")),
       .expected = "invalid job_id"},
      {.name = "invalid_tenant_nul",
       .frame = make_frame(
           kTransitionMsgTransition,
           make_payload("job-1", std::string_view("t\0t", 3), "b.1", "bk", "obj", "COLD")),
       .expected = "invalid tenant"},
      {.name = "empty_bucket_instance",
       .frame = make_frame(kTransitionMsgTransition,
                           make_payload("job-1", "t1", "", "bk", "obj", "COLD")),
       .expected = "invalid bucket_instance_id"},
      {.name = "invalid_bucket_name_ff",
       .frame = make_frame(kTransitionMsgTransition, make_payload("job-1", "t1", "b.1",
                                                                  "b\xff"
                                                                  "k",
                                                                  "obj", "COLD")),
       .expected = "invalid bucket_name"},
      {.name = "discover_nonempty_target_class",
       .frame = make_frame(kTransitionMsgDiscover,
                           make_payload("job-1", "t1", "b.1", "bk", "obj", "COLD")),
       .expected = "discover request target_storage_class must be empty"},
      {.name = "discover_flag_set_mtime_zero",
       .frame =
           make_frame(kTransitionMsgDiscover, make_payload("job-1", "t1", "b.1", "bk", "obj", "",
                                                           kTransitionReqFlagHasExpectedMtime, 0)),
       .expected = "discover request must not set expected_mtime_ns"},
      {.name = "discover_flag_unset_mtime_nonzero",
       .frame = make_frame(kTransitionMsgDiscover,
                           make_payload("job-1", "t1", "b.1", "bk", "obj", "", 0, 42)),
       .expected = "discover request must not set expected_mtime_ns"},
      {.name = "transition_empty_target_class",
       .frame = make_frame(kTransitionMsgTransition,
                           make_payload("job-1", "t1", "b.1", "bk", "obj", "")),
       .expected = "transition request has invalid target_storage_class"},
      {.name = "reserved_request_flags",
       .frame = make_frame(kTransitionMsgTransition,
                           make_payload("job-1", "t1", "b.1", "bk", "obj", "COLD", 0x02, 0)),
       .expected = "reserved request flags set"},
      {.name = "nonzero_mtime_without_flag",
       .frame = make_frame(kTransitionMsgTransition,
                           make_payload("job-1", "t1", "b.1", "bk", "obj", "COLD", 0, 1)),
       .expected = "expected_mtime_ns must be 0 when flag is unset"},

      // Storage key reasons via request decode.
      {.name = "key_empty",
       .frame = make_frame(kTransitionMsgTransition,
                           make_payload("job-1", "t1", "b.1", "bk", "", "COLD")),
       .expected = "empty storage key"},
      {.name = "key_multiple_delimiters",
       .frame = make_frame(kTransitionMsgTransition, make_payload("job-1", "t1", "b.1", "bk",
                                                                  std::string_view("a\xff"
                                                                                   "b\xff"
                                                                                   "c",
                                                                                   5),
                                                                  "COLD")),
       .expected = "multiple 0xFF delimiters in storage key"},
      {.name = "key_empty_object_name",
       .frame = make_frame(kTransitionMsgTransition, make_payload("job-1", "t1", "b.1", "bk",
                                                                  std::string_view("\xff"
                                                                                   "v1",
                                                                                   3),
                                                                  "COLD")),
       .expected = "empty object name before 0xFF delimiter"},
      {.name = "key_empty_version_id",
       .frame = make_frame(
           kTransitionMsgTransition,
           make_payload("job-1", "t1", "b.1", "bk", std::string_view("obj\xff", 4), "COLD")),
       .expected = "empty version ID after 0xFF delimiter"},
      {.name = "key_null_version_id",
       .frame = make_frame(kTransitionMsgTransition,
                           make_payload("job-1", "t1", "b.1", "bk", "obj\xffnull", "COLD")),
       .expected = "version ID cannot be 'null' when delimited with 0xFF"},
      {.name = "key_embedded_nul",
       .frame = make_frame(
           kTransitionMsgTransition,
           make_payload("job-1", "t1", "b.1", "bk", std::string_view("ob\0j", 4), "COLD")),
       .expected = "key contains embedded NUL byte"},
      {.name = "key_invalid_utf8",
       .frame = make_frame(kTransitionMsgTransition,
                           make_payload("job-1", "t1", "b.1", "bk", "bad\x80utf8", "COLD")),
       .expected = "object name is not valid UTF-8"},
      {.name = "key_exceeds_4096",
       .frame = make_frame(kTransitionMsgTransition,
                           make_payload("job-1", "t1", "b.1", "bk", long_valid_key, "COLD")),
       .expected = "storage key exceeds 4096 bytes"},

      // Validation order checks.
      {.name = "order_empty_job_id_and_reserved_flags",
       .frame = make_frame(kTransitionMsgTransition,
                           make_payload("", "t1", "b.1", "bk", "obj", "COLD", 0x02, 0)),
       .expected = "invalid job_id"},
      {.name = "order_discover_mtime_flag_before_reserved_flags",
       .frame = make_frame(kTransitionMsgDiscover,
                           make_payload("job-1", "t1", "b.1", "bk", "obj", "", 0x03, 0)),
       .expected = "discover request must not set expected_mtime_ns"},
      {.name = "order_key_nul_plus_two_delimiters",
       .frame = make_frame(kTransitionMsgTransition, make_payload("job-1", "t1", "b.1", "bk",
                                                                  std::string_view("a\0b\xff"
                                                                                   "c\xff"
                                                                                   "d",
                                                                                   7),
                                                                  "COLD")),
       .expected = "multiple 0xFF delimiters in storage key"},
      {.name = "order_long_key_invalid_utf8",
       .frame = make_frame(kTransitionMsgTransition,
                           make_payload("job-1", "t1", "b.1", "bk", long_invalid_utf8_key, "COLD")),
       .expected = "object name is not valid UTF-8"},
  };

  for (const auto& tc : cases) {
    const auto res = decode_transition_request(tc.frame);
    ASSERT_FALSE(res.has_value()) << tc.name;
    EXPECT_EQ(res.error().kind, ErrorKind::kInvalid) << tc.name;
    EXPECT_EQ(res.error().message, tc.expected) << tc.name;
  }
}

}  // namespace
}  // namespace tiering
