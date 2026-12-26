# 0001. Codec differences from the Go reference

Status: accepted

## Context

The C++ codecs in `core` stay wire- and OMAP-compatible with the Go reference implementation. Two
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
