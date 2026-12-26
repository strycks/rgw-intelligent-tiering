# 0001. Codec differences from the Go reference

Status: accepted

## Context

The C++ codecs in `core` stay wire- and OMAP-compatible with the Go reference implementation. Three
deliberate differences are recorded here.

## Decisions

### 1. Snapshot attribute flags when `SNAPSHOT_PRESENT` is clear (`transition_protocol`)

When `SNAPSHOT_PRESENT` (`0x01`) is `0` in an `RGWT` response frame, `decode_transition_response`
accepts `ID_TAG_REAL` (`0x02`) and `IS_CURRENT` (`0x04`) and returns `std::nullopt` for the
snapshot, dropping those two flag bits. Non-zero `mtime_ns`, `olh_epoch`, or `size`, and non-empty
`storage_class`, are still rejected.

**Reason:** The attribute flags carry no meaning without a snapshot. Rejecting an otherwise valid
response would turn an explicit outcome such as `OVERLOADED` into an indeterminate failure. Because
those bits are discarded, such a frame does not re-encode back to the same bytes.

### 2. Rejecting embedded NUL bytes on `RGWA` encode (`access_event`)

`encode_access_event` rejects embedded NUL (`0x00`) bytes in `tenant`, `bucket_instance`,
`bucket_name`, `object_name`, and `instance`, whereas the Go `FormatWirePacket` does not check for
NUL bytes.

**Reason:** Both the Go `DecodeWirePacket` and the `RGWA` wire specification already reject NUL
bytes in all five fields. Checking on encode prevents callers from emitting datagrams that every
conforming receiver drops.

### 3. Real error reasons instead of `ok` for three malformed `RGWT` requests (`transition_protocol`, `storage_key`)

For a request frame with the response message type (`0x81`), a request header declaring a payload
longer than 8192 bytes, and a well-formed storage key longer than 4096 bytes, `core` returns
`invalid request message type`, `payload exceeds maximum permitted size`, and
`storage key exceeds 4096 bytes`. A header with type `0x81` that also declares more than 4096 bytes
gets `payload exceeds maximum permitted size`, because the size limit for its own type is checked
with the header. The earlier daemon codec answered
`header validation failed: ok` for the first two cases and `request decode failed: ok` for the
third because it formatted the header/key status enum after a separate check failed.

**Reason:** Returning `ok` as the failure reason misleads operators and clients. The set of
accepted and rejected frames is unchanged; only the diagnostic text is fixed.
