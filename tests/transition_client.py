# SPDX-License-Identifier: LGPL-2.1-or-later
"""Pure-Python client for the transition daemon's binary Unix socket protocol."""

from dataclasses import dataclass
import socket
import struct
import uuid

MAGIC = b"RGWT"
VERSION = 0x01

MSG_DISCOVER = 0x01
MSG_TRANSITION = 0x02
MSG_RESPONSE = 0x81

HEADER_LEN = 12

REQ_FLAG_HAS_EXPECTED_MTIME = 0x01

SNAP_PRESENT = 0x01
SNAP_ID_TAG_REAL = 0x02
SNAP_IS_CURRENT = 0x04

OUTCOME_NAMES = {
    1: "DISCOVERED",
    2: "COMPLETED",
    3: "ALREADY_IN_TARGET",
    4: "STALE",
    5: "NOT_FOUND",
    6: "BUSY",
    7: "OVERLOADED",
    8: "RETRYABLE",
    9: "UNKNOWN",
    10: "INVALID_REQUEST",
    11: "UNSUPPORTED",
    12: "INTERNAL_ERROR",
    13: "SHUTTING_DOWN",
}


@dataclass(frozen=True)
class Response:
    outcome: str
    snapshot_flags: int
    error_code: int
    mtime_ns: int
    olh_epoch: int
    size: int
    duration_us: int
    storage_class: str
    job_id: str
    message: str

    @property
    def present(self) -> bool:
        return bool(self.snapshot_flags & SNAP_PRESENT)

    @property
    def id_tag_real(self) -> bool:
        return bool(self.snapshot_flags & SNAP_ID_TAG_REAL)

    @property
    def is_current(self) -> bool:
        return bool(self.snapshot_flags & SNAP_IS_CURRENT)


def encode_storage_key(object_name: str, version_id: str | None = None) -> bytes:
    """Encode an object name and optional non-null version ID as wire storage key K."""
    raw = object_name.encode("utf-8")
    if version_id is None or version_id == "" or version_id == "null":
        return raw
    return raw + b"\xff" + version_id.encode("utf-8")


def _encode_lp(data: bytes) -> bytes:
    return struct.pack(">I", len(data)) + data


def _decode_lp(buf: bytes, offset: int) -> tuple[bytes, int]:
    if offset + 4 > len(buf):
        raise ValueError("truncated length prefix")
    (length,) = struct.unpack_from(">I", buf, offset)
    offset += 4
    if offset + length > len(buf):
        raise ValueError("length prefix exceeds payload")
    return buf[offset : offset + length], offset + length


def encode_request(
    msg_type: int,
    *,
    job_id: str,
    bucket_name: str,
    bucket_instance_id: str,
    object_name: str,
    version_id: str | None = None,
    tenant: str = "",
    target_storage_class: str = "",
    expected_mtime_ns: int | None = None,
) -> bytes:
    """Encode a complete RGWT request frame."""
    key = encode_storage_key(object_name, version_id)
    flags = 0
    mtime_val = 0
    if expected_mtime_ns is not None:
        flags = REQ_FLAG_HAS_EXPECTED_MTIME
        mtime_val = expected_mtime_ns

    payload = b"".join(
        [
            _encode_lp(job_id.encode("ascii")),
            _encode_lp(tenant.encode("utf-8")),
            _encode_lp(bucket_instance_id.encode("utf-8")),
            _encode_lp(bucket_name.encode("utf-8")),
            _encode_lp(key),
            _encode_lp(target_storage_class.encode("ascii")),
            struct.pack(">BQ", flags, mtime_val),
        ]
    )
    header = struct.pack(">4sBBHI", MAGIC, VERSION, msg_type, 0, len(payload))
    return header + payload


def decode_response(frame: bytes) -> Response:
    """Decode and validate a complete RGWT response frame."""
    if len(frame) < HEADER_LEN:
        raise ValueError(f"truncated response header: {len(frame)} bytes")
    magic, version, msg_type, reserved, payload_len = struct.unpack_from(">4sBBHI", frame, 0)
    if magic != MAGIC:
        raise ValueError(f"unexpected magic: {magic!r}")
    if version != VERSION:
        raise ValueError(f"unexpected version: {version}")
    if msg_type != MSG_RESPONSE:
        raise ValueError(f"unexpected message type: {msg_type}")
    if reserved != 0:
        raise ValueError(f"non-zero header reserved field: {reserved}")
    if len(frame) != HEADER_LEN + payload_len:
        raise ValueError(
            f"frame length mismatch: got {len(frame)}, expected {HEADER_LEN + payload_len}"
        )

    payload = frame[HEADER_LEN:]
    if len(payload) < 40:
        raise ValueError(f"truncated response payload: {len(payload)} bytes")

    raw_outcome, snap_flags, resp_reserved, err_code, mtime_ns, olh_epoch, size, dur_us = (
        struct.unpack_from(">BBHiQQQQ", payload, 0)
    )
    if resp_reserved != 0:
        raise ValueError(f"non-zero response reserved field: {resp_reserved}")
    if raw_outcome not in OUTCOME_NAMES:
        raise ValueError(f"unknown outcome code: {raw_outcome}")

    offset = 40
    sc_bytes, offset = _decode_lp(payload, offset)
    job_bytes, offset = _decode_lp(payload, offset)
    msg_bytes, offset = _decode_lp(payload, offset)
    if offset != len(payload):
        raise ValueError(f"trailing response bytes: {len(payload) - offset}")

    return Response(
        outcome=OUTCOME_NAMES[raw_outcome],
        snapshot_flags=snap_flags,
        error_code=err_code,
        mtime_ns=mtime_ns,
        olh_epoch=olh_epoch,
        size=size,
        duration_us=dur_us,
        storage_class=sc_bytes.decode("utf-8"),
        job_id=job_bytes.decode("ascii"),
        message=msg_bytes.decode("utf-8"),
    )


def _recv_exact(sock: socket.socket, count: int) -> bytes:
    chunks = bytearray()
    while len(chunks) < count:
        chunk = sock.recv(count - len(chunks))
        if not chunk:
            raise ConnectionError(f"short read: got {len(chunks)} of {count} bytes")
        chunks.extend(chunk)
    return bytes(chunks)


def send_frame(socket_path: str, frame: bytes, timeout: float = 30.0) -> Response:
    """Open a Unix socket connection, send one request frame, and decode the reply."""
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
        sock.settimeout(timeout)
        sock.connect(socket_path)
        try:
            sock.sendall(frame)
        except (BrokenPipeError, ConnectionResetError):
            # When the accept queue is full or the daemon is shutting down, it sends an error
            # response and closes immediately before reading the request frame.
            pass
        header = _recv_exact(sock, HEADER_LEN)
        _, _, _, _, payload_len = struct.unpack(">4sBBHI", header)
        payload = _recv_exact(sock, payload_len)
    return decode_response(header + payload)


class TransitionClient:
    """High-level wrapper for DISCOVER and TRANSITION requests to a daemon socket."""

    def __init__(self, socket_path: str):
        self.socket_path = socket_path

    def discover(
        self,
        *,
        bucket: str,
        bucket_id: str,
        key: str,
        version_id: str | None = None,
        tenant: str = "",
        job_id: str | None = None,
        timeout: float = 30.0,
    ) -> Response:
        jid = job_id or f"disc-{uuid.uuid4().hex[:12]}"
        frame = encode_request(
            MSG_DISCOVER,
            job_id=jid,
            bucket_name=bucket,
            bucket_instance_id=bucket_id,
            object_name=key,
            version_id=version_id,
            tenant=tenant,
        )
        return send_frame(self.socket_path, frame, timeout=timeout)

    def transition(
        self,
        *,
        bucket: str,
        bucket_id: str,
        key: str,
        target_class: str,
        version_id: str | None = None,
        expected_mtime_ns: int | None = None,
        tenant: str = "",
        job_id: str | None = None,
        timeout: float = 60.0,
    ) -> Response:
        jid = job_id or f"trans-{uuid.uuid4().hex[:12]}"
        frame = encode_request(
            MSG_TRANSITION,
            job_id=jid,
            bucket_name=bucket,
            bucket_instance_id=bucket_id,
            object_name=key,
            version_id=version_id,
            tenant=tenant,
            target_storage_class=target_class,
            expected_mtime_ns=expected_mtime_ns,
        )
        return send_frame(self.socket_path, frame, timeout=timeout)
