# SPDX-License-Identifier: LGPL-2.1-or-later
"""Exercise the ramp executable with invalid input and concurrent RPCs."""

import json
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile

with tempfile.TemporaryDirectory() as directory:
    root = Path(directory)
    source = root / "input.jsonl"
    summary = root / "summary.json"
    address = str(root / "peer.sock")
    args = [
        sys.argv[1], "--input", source, "--summary-json", summary,
        "--discover-first", "--socket", address, "--concurrency=3",
    ]
    source.write_text("x" * (1100 * 1024))
    result = subprocess.run(args, capture_output=True, timeout=5, check=False)
    assert result.returncode == 2 and b"Loaded" not in result.stdout
    assert not summary.exists()
    source.write_text("".join(
        json.dumps(dict(bucket="b", bucket_id="bi", object=str(i), target="COLD")) + "\n"
        for i in range(6)
    ))
    with socket.socket(socket.AF_UNIX) as server:
        server.bind(address)
        server.listen()
        server.settimeout(5)
        with subprocess.Popen(args, stdout=subprocess.PIPE) as proc:
            for _ in range(12):
                peer, _ = server.accept()
                with peer:
                    peer.settimeout(5)
                    header = peer.recv(12, socket.MSG_WAITALL)
                    length = struct.unpack(">I", header[8:])[0]
                    request = peer.recv(length, socket.MSG_WAITALL)
                    op = header[5]
                    if op == 2:
                        assert request.endswith(b"COLD" + struct.pack(">BQ", 1, 123))
                    data = struct.pack(">BBHiQQQQ", op, 1, 0, 0, 123, 0, 512, 10)
                    data += struct.pack(">I4sII", 4, b"COLD", 0, 0)
                    peer.sendall(struct.pack(">4sBBHI", b"RGWT", 1, 129, 0, len(data)) + data)
            output, _ = proc.communicate(timeout=5)
            assert proc.returncode == 0 and b"RAMP BENCHMARK SUMMARY" in output
    report = json.loads(summary.read_text())
    assert list(report.keys()) == [
        "items_total", "items_by_final", "discover_attempts", "transition_attempts",
        "transition_attempts_by_outcome", "transport_errors", "completed_objects_per_sec",
        "finished_items_per_sec", "transition_attempts_per_sec", "completed_logical_bytes",
        "completed_logical_mib_per_sec", "transition_attempt_latency_p50_us",
        "transition_attempt_latency_p95_us", "transition_attempt_latency_p99_us",
        "item_latency_p50_us", "item_latency_p95_us", "item_latency_p99_us",
        "completed_item_latency_p50_us", "completed_item_latency_p95_us",
        "completed_item_latency_p99_us", "elapsed_us",
    ]
    assert report["items_by_final"] == {"COMPLETED": 6}
    assert report["transition_attempts_by_outcome"] == {"COMPLETED": 6}
    assert report["discover_attempts"] == report["transition_attempts"] == 6
    assert report["completed_logical_bytes"] == 3072
    assert report["transition_attempt_latency_p50_us"] is not None
    # Bad --concurrency before --help fails with exit code 2 in argument order.
    bad = subprocess.run(
        [sys.argv[1], "--concurrency", " 2", "--help"],
        capture_output=True, timeout=5, check=False,
    )
    assert bad.returncode == 2
    bad_order = subprocess.run(
        [sys.argv[1], "--concurrency=abc", "--help"],
        capture_output=True, timeout=5, check=False,
    )
    assert bad_order.returncode == 2 and b"invalid value" in bad_order.stderr
    bad_dash = subprocess.run(
        [sys.argv[1], "---concurrency=2"],
        capture_output=True, timeout=5, check=False,
    )
    assert bad_dash.returncode == 2 and b"bad flag syntax" in bad_dash.stderr
