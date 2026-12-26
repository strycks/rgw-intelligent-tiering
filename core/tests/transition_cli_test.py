# SPDX-License-Identifier: LGPL-2.1-or-later
"""Check the CLI boundary using an independent RGWT peer."""

import json
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile


def field(value):
    return struct.pack(">I", len(value)) + value


EXPECTED_KEYS = [
    "outcome", "error_code", "mtime_ns", "olh_epoch", "size", "storage_class",
    "duration_us", "message", "snapshot_flags", "snapshot_present",
    "id_tag_real", "is_current", "job_id",
]


def check_reply(server, args, outcome, flags, status, expected_op=2):
    with subprocess.Popen(args, stdout=subprocess.PIPE) as proc:
        peer, _ = server.accept()
        with peer:
            peer.settimeout(5)
            header = peer.recv(12, socket.MSG_WAITALL)
            length = struct.unpack(">I", header[8:])[0]
            request = peer.recv(length, socket.MSG_WAITALL)
            assert header[:6] == struct.pack(">4sBB", b"RGWT", 1, expected_op)
            assert field(b"object\xffversion") in request
            if expected_op == 2:
                assert struct.pack(">Q", 2**64 - 1) in request
            mtime = 1700000000123456789 if flags & 1 else 0
            storage = b"COLD" if flags & 1 else b""
            payload = struct.pack(">BBHiQQQQ", outcome, flags, 0, 0, mtime, 0, 0, 5000)
            payload += field(storage) + field(b"job-12345") + field(b"test message")
            peer.sendall(struct.pack(">4sBBHI", b"RGWT", 1, 129, 0, len(payload)) + payload)
        output, _ = proc.communicate(timeout=5)
        assert proc.returncode == status
        result = json.loads(output)
        assert list(result.keys()) == EXPECTED_KEYS
        # Without a snapshot the codec drops the two attribute bits (ADR 0001).
        expected = flags if flags & 1 else 0
        assert result["snapshot_flags"] == expected
        assert result["snapshot_present"] == bool(expected & 1)
        assert result["id_tag_real"] == bool(expected & 2)
        assert result["is_current"] == bool(expected & 4)
        assert result["mtime_ns"] == str(mtime)
        assert result["job_id"] == "job-12345"
        if outcome == 2:
            assert result["outcome"] == "COMPLETED"


with tempfile.TemporaryDirectory() as directory:
    path = str(Path(directory) / "daemon.sock")
    args = [
        sys.argv[1], "--socket", path, "--job-id=job-12345", "-bucket", "bucket",
        "--bucket-id", "id", "--object", "object", "--version-id", "version",
        "--expected-mtime-ns", str(2**64 - 1), "--target", "COLD", "--timeout=1m0.5s",
    ]
    discover_args = [
        sys.argv[1], "--socket", path, "--op", "discover", "--job-id=job-12345",
        "-bucket", "bucket", "--bucket-id", "id", "--object", "object",
        "--version-id", "version",
    ]
    with socket.socket(socket.AF_UNIX) as server:
        server.bind(path)
        server.listen()
        server.settimeout(5)
        for bits in range(8):
            check_reply(server, args, 2, bits, 0)
        for code, exit_code in [
            (1, 0), (3, 0), (4, 2), (5, 3),
            (6, 4), (7, 4), (8, 4), (9, 4), (10, 4), (11, 4), (12, 4), (13, 4),
        ]:
            check_reply(server, args, code, 0, exit_code)
        check_reply(server, discover_args, 1, 1, 0, expected_op=1)
    assert subprocess.run(args, check=False).returncode == 5
    assert subprocess.run(args[:1], check=False).returncode == 4
    assert subprocess.run([*args, "--op", "invalid"], check=False).returncode == 4
    assert subprocess.run(
        [sys.argv[1], "---socket", path], check=False, stderr=subprocess.DEVNULL
    ).returncode == 2
    assert subprocess.run(
        [*args[:1], "--bucket", "b", "--bucket-id", "i", "--object", "o",
         "--expected-mtime-ns", "nope"],
        check=False, stderr=subprocess.DEVNULL,
    ).returncode == 4
    assert subprocess.run(
        [*args[:1], "--timeout=bad"], check=False, stderr=subprocess.DEVNULL
    ).returncode == 2
