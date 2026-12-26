# SPDX-License-Identifier: LGPL-2.1-or-later
"""Operational tests under slow clients, blocked stdout pipes, and shutdown."""

import array
from concurrent.futures import ThreadPoolExecutor
import fcntl
import json
import math
import os
from pathlib import Path
import select
import signal
import socket
import struct
import termios
import threading
import time
import uuid

import pytest

from cluster import COLD_CLASS, assert_s3_object, md5_bytes
from daemon import DaemonHandle, wait_until
from transition_client import (
    HEADER_LEN,
    MSG_DISCOVER,
    decode_response,
    encode_request,
)

F_GETPIPE_SZ = 1032
LOG_SINK_CAPACITY = 4096

# Golden DISCOVER frame (UTF-8 object key "tài-liệu") from the wire specification.
GOLDEN_DISCOVER_FRAME = bytes.fromhex(
    "524757540101000000000046000000056a6f622d320000000774656e616e7431"
    "0000000a7a6f6e652e3132332e3400000004646f63730000000b74c3a0692d6c"
    "69e1bb877500000000000000000000000000"
)


def _pipe_size(fifo_path: Path) -> int:
    fd = os.open(str(fifo_path), os.O_RDONLY | os.O_NONBLOCK)
    try:
        return int(fcntl.fcntl(fd, F_GETPIPE_SZ))
    finally:
        os.close(fd)


def _fifo_fionread(fifo_path: Path) -> int:
    fd = os.open(str(fifo_path), os.O_RDONLY | os.O_NONBLOCK)
    try:
        buf = array.array("i", [0])
        fcntl.ioctl(fd, termios.FIONREAD, buf)
        return int(buf[0])
    finally:
        os.close(fd)


def _avg_line_len(path: Path) -> int:
    lines = path.read_bytes().splitlines(keepends=True)
    if not lines:
        return 100
    return max(1, sum(len(line) for line in lines) // len(lines))


def _writer_blocked(daemon: DaemonHandle) -> bool:
    assert daemon.proc is not None
    pid = daemon.proc.pid
    for wchan_path in Path(f"/proc/{pid}/task").glob("*/wchan"):
        try:
            text = wchan_path.read_text()
        except OSError:
            continue
        if "pipe_write" in text or "pipe_wait_writable" in text:
            return True
    try:
        return _fifo_fionread(daemon.fifo_path) >= _pipe_size(daemon.fifo_path)
    except OSError:
        return False


def _fill_logs(
    daemon: DaemonHandle,
    bucket: str,
    bucket_id: str,
    keys: list[str],
    count: int,
    concurrency: int = 3,
) -> None:
    assert len(keys) >= concurrency

    def run_worker(worker_idx: int) -> None:
        key = keys[worker_idx]
        iters = (count + concurrency - 1 - worker_idx) // concurrency
        for _ in range(iters):
            resp = daemon.client.transition(
                bucket=bucket,
                bucket_id=bucket_id,
                key=key,
                target_class=COLD_CLASS,
                timeout=15.0,
            )
            assert resp.outcome == "ALREADY_IN_TARGET"

    with ThreadPoolExecutor(max_workers=concurrency) as pool:
        list(pool.map(run_worker, range(concurrency)))


def _assert_all_stdout_lines_valid_json(stdout_path: Path) -> list[dict]:
    records: list[dict] = []
    for line in stdout_path.read_text(errors="replace").splitlines():
        line = line.strip()
        if not line:
            continue
        records.append(json.loads(line))
    return records


def _p95_ns(values: list[int]) -> int:
    ordered = sorted(values)
    idx = min(int(len(ordered) * 0.95), len(ordered) - 1)
    return ordered[idx]


def test_client_timeout_during_copy_leaves_transition_running_until_complete(
    s3, bucket_factory, daemon_factory
):
    daemon = daemon_factory(copy_delay_sec=2.5, worker_threads=2, metrics_interval_ms=1000)
    bucket, bucket_id = bucket_factory("none")
    key = "timeout-copy-object"
    body = b"timeout-copy-payload"
    expected_md5 = md5_bytes(body)
    s3.put_object(Bucket=bucket, Key=key, Body=body)
    job_id = f"job-timeout-{uuid.uuid4().hex[:8]}"
    prev_delays = daemon.copy_delay_count()

    with pytest.raises((TimeoutError, socket.timeout)):
        daemon.client.transition(
            bucket=bucket,
            bucket_id=bucket_id,
            key=key,
            target_class=COLD_CLASS,
            job_id=job_id,
            timeout=0.3,
        )

    delay_deadline = daemon.wait_copy_delay(after_count=prev_delays)
    saw_busy = False
    final_outcome = ""
    poll_deadline = time.monotonic() + 30.0
    while time.monotonic() < poll_deadline:
        poll = daemon.client.transition(
            bucket=bucket,
            bucket_id=bucket_id,
            key=key,
            target_class=COLD_CLASS,
            timeout=15.0,
        )
        assert poll.outcome != "COMPLETED", (
            "poll unexpectedly returned COMPLETED instead of BUSY/ALREADY_IN_TARGET"
        )
        if poll.outcome == "BUSY":
            if not saw_busy:
                daemon.assert_before_deadline(delay_deadline, "first BUSY poll")
            saw_busy = True
        elif poll.outcome == "ALREADY_IN_TARGET":
            final_outcome = poll.outcome
            break
        time.sleep(0.1)

    assert saw_busy, "expected at least one BUSY response while copy delay was active"
    assert final_outcome == "ALREADY_IN_TARGET"

    ev = daemon.transition_event(job_id, timeout=10.0)
    assert ev["outcome"] == "COMPLETED"
    assert ev["decision"] == "rc_ok"
    assert_s3_object(s3, bucket, key, storage_class=COLD_CLASS, md5_hex=expected_md5)


def test_blocked_stdout_pipe_drops_logs_without_blocking_rpcs(
    s3, bucket_factory, daemon_factory
):
    daemon = daemon_factory(worker_threads=4, stdout_fifo=True)
    bucket, bucket_id = bucket_factory("none")
    keys = [f"blocked-log-{i}" for i in range(20)]
    for key in keys:
        s3.put_object(Bucket=bucket, Key=key, Body=f"content-{key}".encode())
        init = daemon.client.transition(
            bucket=bucket, bucket_id=bucket_id, key=key, target_class=COLD_CLASS
        )
        assert init.outcome == "COMPLETED"

    base_latencies: list[int] = []
    for key in keys:
        t0 = time.monotonic_ns()
        resp = daemon.client.transition(
            bucket=bucket, bucket_id=bucket_id, key=key, target_class=COLD_CLASS
        )
        base_latencies.append(time.monotonic_ns() - t0)
        assert resp.outcome == "ALREADY_IN_TARGET"
    p95_base = _p95_ns(base_latencies)

    pipe_sz = _pipe_size(daemon.fifo_path)
    line_len = _avg_line_len(daemon.stdout_path)
    fill_count = math.ceil((LOG_SINK_CAPACITY + pipe_sz / line_len) * 1.2)

    daemon.stop_fifo_reader()
    _fill_logs(daemon, bucket, bucket_id, keys, fill_count, concurrency=3)
    wait_until(
        lambda: _writer_blocked(daemon), timeout=10.0, interval=0.05, description="FIFO writer blocked"
    )

    stuck_latencies: list[int] = []
    for key in keys:
        t0 = time.monotonic_ns()
        resp = daemon.client.transition(
            bucket=bucket, bucket_id=bucket_id, key=key, target_class=COLD_CLASS
        )
        stuck_latencies.append(time.monotonic_ns() - t0)
        assert resp.outcome == "ALREADY_IN_TARGET"
    p95_stuck = _p95_ns(stuck_latencies)
    assert p95_stuck <= p95_base * 2, f"p95 degraded: stuck={p95_stuck}ns > 2 * base={p95_base}ns"

    daemon.resume_fifo_reader(wait_eof=False)
    daemon.stop()
    records = _assert_all_stdout_lines_valid_json(daemon.stdout_path)
    metrics = [rec for rec in records if rec.get("event") == "metrics"]
    assert metrics and metrics[-1]["log_records_dropped"] > 0


def test_sigterm_with_blocked_stdout_pipe_exits_within_budget(
    s3, bucket_factory, daemon_factory
):
    daemon = daemon_factory(worker_threads=4, shutdown_grace_ms=2000, stdout_fifo=True)
    bucket, bucket_id = bucket_factory("none")
    keys = [f"idle-blocked-{i}" for i in range(20)]
    for key in keys:
        s3.put_object(Bucket=bucket, Key=key, Body=f"content-{key}".encode(), StorageClass=COLD_CLASS)
    warm = daemon.client.transition(
        bucket=bucket, bucket_id=bucket_id, key=keys[0], target_class=COLD_CLASS
    )
    assert warm.outcome == "ALREADY_IN_TARGET"

    pipe_sz = _pipe_size(daemon.fifo_path)
    line_len = _avg_line_len(daemon.stdout_path)
    fill_count = math.ceil((LOG_SINK_CAPACITY + pipe_sz / line_len) * 1.2)

    daemon.stop_fifo_reader()
    _fill_logs(daemon, bucket, bucket_id, keys, fill_count, concurrency=3)
    wait_until(
        lambda: _writer_blocked(daemon), timeout=10.0, interval=0.05, description="FIFO writer blocked"
    )

    t0 = time.monotonic()
    rc = daemon.stop(sig=signal.SIGTERM, timeout=15.0, resume_fifo=False)
    elapsed = time.monotonic() - t0
    daemon.resume_fifo_reader(wait_eof=True, timeout=10.0)

    assert rc in {0, 3}
    assert elapsed <= 14.0, f"shutdown took {elapsed:.2f}s (budget 14s)"


def test_sigterm_with_blocked_stdout_pipe_and_inflight_copy_forces_exit(
    s3, bucket_factory, daemon_factory
):
    grace_ms = 1000
    grace_s = grace_ms / 1000.0
    daemon = daemon_factory(
        worker_threads=4,
        metrics_interval_ms=1000,
        shutdown_grace_ms=grace_ms,
        copy_delay_sec=5.0,
        stdout_fifo=True,
    )
    bucket, bucket_id = bucket_factory("none")
    keys = [f"saturated-fill-{i}" for i in range(20)]
    for key in keys:
        s3.put_object(
            Bucket=bucket, Key=key, Body=f"content-{key}".encode(), StorageClass=COLD_CLASS
        )
    warm = daemon.client.transition(
        bucket=bucket, bucket_id=bucket_id, key=keys[0], target_class=COLD_CLASS
    )
    assert warm.outcome == "ALREADY_IN_TARGET"

    active_key = "saturated-inflight-copy"
    s3.put_object(Bucket=bucket, Key=active_key, Body=b"inflight-copy-payload")
    pipe_sz = _pipe_size(daemon.fifo_path)
    line_len = _avg_line_len(daemon.stdout_path)
    fill_count = math.ceil((LOG_SINK_CAPACITY + pipe_sz / line_len) * 1.2)
    prev_delays = daemon.copy_delay_count()

    with ThreadPoolExecutor(max_workers=1) as pool:
        main_future = pool.submit(
            daemon.client.transition,
            bucket=bucket,
            bucket_id=bucket_id,
            key=active_key,
            target_class=COLD_CLASS,
            timeout=30.0,
        )
        delay_deadline = daemon.wait_copy_delay(after_count=prev_delays)
        wait_until(
            lambda: any(ev.get("inflight", 0) >= 1 for ev in daemon.metrics_events()),
            timeout=10.0,
            description="inflight >= 1 in metrics",
        )

        daemon.stop_fifo_reader()
        _fill_logs(daemon, bucket, bucket_id, keys, fill_count, concurrency=3)
        wait_until(
            lambda: _writer_blocked(daemon),
            timeout=10.0,
            interval=0.05,
            description="FIFO writer blocked",
        )

        assert not main_future.done(), "main transition completed before SIGTERM"
        daemon.assert_before_deadline(delay_deadline, "SIGTERM with blocked stdout")

        t0 = time.monotonic()
        rc = daemon.stop(sig=signal.SIGTERM, timeout=15.0, resume_fifo=False)
        elapsed = time.monotonic() - t0
        daemon.resume_fifo_reader(wait_eof=True, timeout=10.0)

        with pytest.raises((ConnectionError, OSError)):
            main_future.result(timeout=10.0)

    # With stdout blocked, shutdown_forced cannot leave the saturated LogSink. Prove instead that
    # the grace timer (and not the watchdog 10 s later) terminated the process.
    assert rc == 3
    assert elapsed >= grace_s, f"forced shutdown exited too early: {elapsed:.2f}s < {grace_s:.2f}s"
    assert elapsed < grace_s + 5.0, (
        f"forced shutdown took {elapsed:.2f}s, too close to watchdog deadline ({grace_s + 10.0:.2f}s)"
    )
    records = _assert_all_stdout_lines_valid_json(daemon.stdout_path)
    assert any(rec.get("event") == "ready" for rec in records)


def test_slow_client_times_out_without_blocking_parallel_discover(
    s3, bucket_factory, daemon_factory
):
    # Long enough that a short stall of a busy cluster cannot delay the parallel request past it.
    read_timeout_s = 4.0
    daemon = daemon_factory(
        request_read_timeout_ms=int(read_timeout_s * 1000), metrics_interval_ms=1000
    )
    bucket, bucket_id = bucket_factory("none")
    key = "slow-client-target"
    s3.put_object(Bucket=bucket, Key=key, Body=b"slow-client-payload")

    sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    sock.connect(str(daemon.socket_path))
    t_connect = time.monotonic()
    sock.sendall(GOLDEN_DISCOVER_FRAME[:1])

    closed = threading.Event()
    eof_info: dict[str, float] = {}
    parallel_result: dict = {}

    def watch_closure() -> None:
        poller = select.poll()
        poller.register(
            sock, select.POLLIN | select.POLLHUP | select.POLLERR | select.POLLRDHUP
        )
        deadline = t_connect + read_timeout_s + 4.0
        while not closed.is_set() and time.monotonic() < deadline:
            events = poller.poll(20)
            if not events:
                continue
            eof_info["t_eof"] = time.monotonic()
            closed.set()
            return

    def run_parallel() -> None:
        p_req = encode_request(
            MSG_DISCOVER,
            job_id="job-parallel-discover",
            bucket_name=bucket,
            bucket_instance_id=bucket_id,
            object_name=key,
        )
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as psock:
            psock.settimeout(5.0)
            psock.connect(str(daemon.socket_path))
            psock.sendall(p_req)
            buf = bytearray()
            while len(buf) < HEADER_LEN:
                chunk = psock.recv(HEADER_LEN - len(buf))
                if not chunk:
                    raise ConnectionError("short parallel response header")
                buf.extend(chunk)
            (_magic, _ver, _mt, _res, plen) = struct.unpack(">4sBBHI", buf)
            while len(buf) < HEADER_LEN + plen:
                chunk = psock.recv(HEADER_LEN + plen - len(buf))
                if not chunk:
                    raise ConnectionError("short parallel response payload")
                buf.extend(chunk)
        parallel_result["t_done"] = time.monotonic()
        parallel_result["resp"] = decode_response(bytes(buf))

    watcher = threading.Thread(target=watch_closure)
    watcher.start()
    parallel = threading.Thread(target=run_parallel)
    parallel.start()

    try:
        for b_val in GOLDEN_DISCOVER_FRAME[1:]:
            if closed.wait(0.15):
                break
            sent = sock.send(bytes([b_val]))
            if sent == 0:
                eof_info.setdefault("t_eof", time.monotonic())
                closed.set()
                break
    except (BrokenPipeError, ConnectionResetError, OSError):
        eof_info.setdefault("t_eof", time.monotonic())
        closed.set()

    watcher.join(timeout=read_timeout_s + 5.0)
    parallel.join(timeout=10.0)
    sock.close()

    assert "t_eof" in eof_info, "slow client socket was not closed by daemon"
    t_eof = eof_info["t_eof"]
    eof_duration = t_eof - t_connect
    assert parallel_result["resp"].outcome == "DISCOVERED"
    assert parallel_result["t_done"] < t_eof
    assert read_timeout_s - 0.1 <= eof_duration <= read_timeout_s + 1.0, (
        f"slow client was closed after {eof_duration:.3f}s, expected about {read_timeout_s}s"
    )

    daemon.stop()
    assert daemon.metrics_events()[-1]["requests_timed_out"] == 1
