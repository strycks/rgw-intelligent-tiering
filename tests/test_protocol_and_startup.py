# SPDX-License-Identifier: LGPL-2.1-or-later
"""Raw protocol validation, startup/config overrides, socket safety, and signal tests."""

from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import signal
import socket
import struct
import subprocess
import time

from cluster import COLD_CLASS, assert_s3_absent, assert_s3_object, md5_bytes
from daemon import wait_until
from transition_client import (
    HEADER_LEN,
    MAGIC,
    MSG_DISCOVER,
    MSG_RESPONSE,
    VERSION,
    decode_response,
    send_frame,
)


def _daemon_env(binary: Path) -> dict[str, str]:
    env = dict(os.environ)
    lib_dir = binary.parent.parent / "lib"
    if lib_dir.is_dir():
        existing = env.get("LD_LIBRARY_PATH", "")
        env["LD_LIBRARY_PATH"] = f"{lib_dir}:{existing}" if existing else str(lib_dir)
    return env


def _send_raw_and_read(socket_path: Path, data: bytes, timeout: float = 5.0) -> bytes:
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
        sock.settimeout(timeout)
        sock.connect(str(socket_path))
        sock.sendall(data)
        buf = bytearray()
        while True:
            chunk = sock.recv(4096)
            if not chunk:
                break
            buf.extend(chunk)
    return bytes(buf)


def _write_hostile_ceph_conf(base_conf: Path, out_conf: Path, log_dir: Path) -> None:
    log_dir.mkdir(parents=True, exist_ok=True)
    hostile_section = (
        "\n[client.admin]\n"
        "log_to_file = true\n"
        f"log_file = {log_dir / 'daemon.log'}\n"
        "log_to_stderr = false\n"
        "err_to_stderr = false\n"
        "rgw_cache_enabled = true\n"
        "rados_osd_op_timeout = 30\n"
        "rados_mon_op_timeout = 30\n"
    )
    out_conf.write_text(base_conf.read_text() + hostile_section)


def _assert_effective_ceph_config(cluster, daemon, expected_osd: int, expected_mon: int) -> None:
    stderr_lines = [
        line for line in daemon.stderr_text().splitlines() if "effective ceph config" in line
    ]
    assert stderr_lines, "expected 'effective ceph config' line in daemon stderr"
    assert "effective ceph config" not in daemon.stdout_path.read_text(errors="replace")
    assert any(ev.get("event") == "ready" for ev in daemon.events())
    assert '"event":"ready"' not in daemon.stderr_text()
    eff_line = stderr_lines[0]
    expected_tokens = (
        "rgw_cache_enabled=false",
        "log_to_stderr=true",
        "err_to_stderr=true",
        "log_to_file=false",
        "log_file=",
        f"rados_osd_op_timeout={expected_osd}",
        f"rados_mon_op_timeout={expected_mon}",
    )
    for token in expected_tokens:
        assert token in eff_line, f"missing {token!r} in {eff_line!r}"

    asok = Path(daemon.config["admin_socket_path"])
    assert asok.exists()
    assert cluster.admin_daemon(asok, "config", "get", "rgw_cache_enabled")["rgw_cache_enabled"] == "false"
    assert cluster.admin_daemon(asok, "config", "get", "log_to_stderr")["log_to_stderr"] == "true"
    assert cluster.admin_daemon(asok, "config", "get", "err_to_stderr")["err_to_stderr"] == "true"
    assert cluster.admin_daemon(asok, "config", "get", "log_to_file")["log_to_file"] == "false"
    assert cluster.admin_daemon(asok, "config", "get", "log_file")["log_file"] == ""
    osd_val = str(
        cluster.admin_daemon(asok, "config", "get", "rados_osd_op_timeout")["rados_osd_op_timeout"]
    )
    mon_val = str(
        cluster.admin_daemon(asok, "config", "get", "rados_mon_op_timeout")["rados_mon_op_timeout"]
    )
    assert osd_val.split(".")[0] == str(expected_osd)
    assert mon_val.split(".")[0] == str(expected_mon)


def test_bad_magic_header_returns_invalid_request_and_daemon_stays_healthy(
    s3, bucket_factory, daemon_factory
):
    daemon = daemon_factory(metrics_interval_ms=1000)
    bucket, bucket_id = bucket_factory("none")
    key = "bad-magic-object"
    s3.put_object(Bucket=bucket, Key=key, Body=b"bad-magic-payload")

    raw_resp = _send_raw_and_read(daemon.socket_path, b"BADM\x01\x01\x00\x00\x00\x00\x00\x00")
    resp = decode_response(raw_resp)
    assert resp.outcome == "INVALID_REQUEST"
    assert resp.job_id == ""
    assert resp.snapshot_flags == 0
    assert resp.message == "header validation failed: invalid magic (expected RGWT)"

    disc = daemon.client.discover(bucket=bucket, bucket_id=bucket_id, key=key)
    assert disc.outcome == "DISCOVERED"

    daemon.stop()
    assert daemon.metrics_events()[-1]["requests_invalid"] == 1


def test_oversized_payload_header_rejected_immediately(s3, bucket_factory, daemon_factory):
    daemon = daemon_factory(metrics_interval_ms=1000)
    bucket, bucket_id = bucket_factory("none")
    key = "oversized-header-object"
    s3.put_object(Bucket=bucket, Key=key, Body=b"oversized-header-payload")

    hdr = struct.pack(">4sBBHI", MAGIC, VERSION, MSG_DISCOVER, 0, 65536)
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
        sock.settimeout(3.0)
        sock.connect(str(daemon.socket_path))
        sock.sendall(hdr)
        try:
            sock.sendall(b"A" * 1024)
        except (BrokenPipeError, ConnectionResetError):
            pass
        chunks: list[bytes] = []
        t_resp: float | None = None
        try:
            while True:
                data = sock.recv(1024)
                if not data:
                    break
                if t_resp is None:
                    t_resp = time.monotonic()
                chunks.append(data)
        except ConnectionResetError:
            pass
        t_close = time.monotonic()

    assert chunks, "daemon reset connection without sending INVALID_REQUEST response"
    assert t_resp is not None and t_resp <= t_close
    resp = decode_response(b"".join(chunks))
    assert resp.outcome == "INVALID_REQUEST"
    assert resp.job_id == ""
    assert resp.snapshot_flags == 0
    assert resp.message == "header validation failed: payload exceeds maximum permitted size"

    disc = daemon.client.discover(bucket=bucket, bucket_id=bucket_id, key=key)
    assert disc.outcome == "DISCOVERED"

    daemon.stop()
    assert daemon.metrics_events()[-1]["requests_invalid"] == 1


def test_malformed_requests_report_adr_0001_error_reasons(daemon_factory):
    daemon = daemon_factory(metrics_interval_ms=1000)

    # 1. Response message type (0x81) with payload length within response limit (4096).
    resp_type_hdr = struct.pack(">4sBBHI", MAGIC, VERSION, MSG_RESPONSE, 0, 0)
    r1 = send_frame(str(daemon.socket_path), resp_type_hdr)
    assert r1.outcome == "INVALID_REQUEST"
    assert r1.message == "header validation failed: invalid request message type"

    # 2. Response message type (0x81) declaring payload > 4096 bytes.
    resp_type_big_hdr = struct.pack(">4sBBHI", MAGIC, VERSION, MSG_RESPONSE, 0, 4097)
    r2 = send_frame(str(daemon.socket_path), resp_type_big_hdr)
    assert r2.outcome == "INVALID_REQUEST"
    assert r2.message == "header validation failed: payload exceeds maximum permitted size"

    # 3. Request header declaring payload > 8192 bytes.
    req_big_hdr = struct.pack(">4sBBHI", MAGIC, VERSION, MSG_DISCOVER, 0, 8193)
    r3 = send_frame(str(daemon.socket_path), req_big_hdr)
    assert r3.outcome == "INVALID_REQUEST"
    assert r3.message == "header validation failed: payload exceeds maximum permitted size"

    # 4. Well-formed storage key longer than 4096 bytes.
    def lp(raw: bytes) -> bytes:
        return struct.pack(">I", len(raw)) + raw

    long_key = b"a" * 4097
    payload = b"".join(
        [
            lp(b"job-long-key"),
            lp(b""),
            lp(b"zone.1.1"),
            lp(b"bucket"),
            lp(long_key),
            lp(b""),
            struct.pack(">BQ", 0, 0),
        ]
    )
    frame = struct.pack(">4sBBHI", MAGIC, VERSION, MSG_DISCOVER, 0, len(payload)) + payload
    assert len(frame) - HEADER_LEN <= 8192
    r4 = send_frame(str(daemon.socket_path), frame)
    assert r4.outcome == "INVALID_REQUEST"
    assert r4.message == "request decode failed: storage key exceeds 4096 bytes"

    daemon.stop()
    assert daemon.metrics_events()[-1]["requests_invalid"] == 4


def test_startup_rejects_bad_cli_and_config_without_creating_socket_or_lock(
    tmp_path: Path, daemon_bin: Path, daemon_factory
):
    env = _daemon_env(daemon_bin)

    # 1. Missing config file.
    missing_cfg = tmp_path / "nonexistent.json"
    p1 = subprocess.run(
        [str(daemon_bin), "--config", str(missing_cfg)],
        env=env,
        capture_output=True,
        timeout=15.0,
    )
    assert p1.returncode == 2
    assert "failed to open config file" in p1.stderr.decode(errors="replace")
    assert not (tmp_path / "nonexistent.sock").exists()
    assert not (tmp_path / "nonexistent.lock").exists()

    # 2. Invalid JSON.
    bad_json = tmp_path / "bad.json"
    bad_json.write_text("NOT_JSON\n")
    p2 = subprocess.run(
        [str(daemon_bin), "--config", str(bad_json)],
        env=env,
        capture_output=True,
        timeout=15.0,
    )
    assert p2.returncode == 2
    assert "expected '{' at start of JSON object" in p2.stderr.decode(errors="replace")
    assert not (tmp_path / "bad.sock").exists()
    assert not (tmp_path / "bad.lock").exists()

    # 3. Unknown CLI flag.
    p3 = subprocess.run(
        [str(daemon_bin), "--invalid-flag-xyz"],
        env=env,
        cwd=tmp_path,
        capture_output=True,
        timeout=15.0,
    )
    assert p3.returncode == 2
    assert (
        "Usage: rgw-tier-transitiond --config <absolute-path-to-config.json>"
        in p3.stderr.decode(errors="replace")
    )
    assert not any(path.suffix in {".sock", ".lock"} for path in tmp_path.iterdir())

    # 4. Out-of-range request_read_timeout_ms.
    bad_range = daemon_factory(
        auto_start=False,
        socket_path=str(tmp_path / "range.sock"),
        lock_path=str(tmp_path / "range.lock"),
        request_read_timeout_ms=100_000_000,
    )
    p4 = subprocess.run(
        [str(daemon_bin), "--config", str(bad_range.config_path)],
        env=env,
        capture_output=True,
        timeout=15.0,
    )
    assert p4.returncode == 2
    assert (
        "invalid request_read_timeout_ms: must be between 100 and 600000"
        in p4.stderr.decode(errors="replace")
    )
    assert not (tmp_path / "range.sock").exists()
    assert not (tmp_path / "range.lock").exists()


def test_socket_path_replaces_stale_socket_and_refuses_file_or_symlink(
    tmp_path: Path, daemon_bin: Path, daemon_factory
):
    run_dir = tmp_path / "sock-test"
    run_dir.mkdir()
    sock_path = run_dir / "transition.sock"
    env = _daemon_env(daemon_bin)

    # (a) Stale Unix socket is replaced with a new inode.
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as stale:
        stale.bind(str(sock_path))
    holder = sock_path.with_suffix(".holder")
    os.link(sock_path, holder)
    orig_inode = os.stat(sock_path).st_ino

    daemon = daemon_factory(run_dir=run_dir)
    new_inode = os.stat(sock_path).st_ino
    holder.unlink()
    assert orig_inode != new_inode
    daemon.stop()
    sock_path.unlink(missing_ok=True)

    # (b) Regular file at socket_path is rejected and left untouched.
    sock_path.write_text("regular file content")
    orig_file_inode = os.stat(sock_path).st_ino
    p_file = subprocess.run(
        [str(daemon_bin), "--config", str(daemon.config_path)],
        env=env,
        capture_output=True,
        timeout=15.0,
    )
    assert p_file.returncode != 0
    assert os.stat(sock_path).st_ino == orig_file_inode
    assert sock_path.read_text() == "regular file content"
    sock_path.unlink()

    # (c) Symlink at socket_path is rejected and left untouched.
    os.symlink("/tmp", sock_path)
    p_link = subprocess.run(
        [str(daemon_bin), "--config", str(daemon.config_path)],
        env=env,
        capture_output=True,
        timeout=15.0,
    )
    assert p_link.returncode != 0
    assert os.readlink(sock_path) == "/tmp"
    sock_path.unlink()


def test_delete_at_pretransition_returns_unknown_enoent(s3, bucket_factory, daemon_factory):
    daemon = daemon_factory(pause_hooks=True)
    bucket, bucket_id = bucket_factory("none")
    key = "pretransition-delete"
    s3.put_object(Bucket=bucket, Key=key, Body=b"pretransition-delete-body")

    disc = daemon.client.discover(bucket=bucket, bucket_id=bucket_id, key=key)
    daemon.hooks.arm("pretransition")
    with ThreadPoolExecutor(max_workers=1) as pool:
        future = pool.submit(
            daemon.client.transition,
            bucket=bucket,
            bucket_id=bucket_id,
            key=key,
            target_class=COLD_CLASS,
            expected_mtime_ns=disc.mtime_ns,
        )
        daemon.hooks.wait_reached("pretransition")
        s3.delete_object(Bucket=bucket, Key=key)
        daemon.hooks.release("pretransition")
        resp = future.result(timeout=30)

    assert resp.outcome == "UNKNOWN"
    assert resp.error_code == -2
    assert daemon.transition_event(resp.job_id)["decision"] == "rc_enoent"
    assert_s3_absent(s3, bucket, key)


def test_overwrite_at_pretransition_never_reports_completed_and_preserves_new_object(
    s3, bucket_factory, daemon_factory
):
    daemon = daemon_factory(pause_hooks=True)
    bucket, bucket_id = bucket_factory("none")
    key = "pretransition-overwrite"
    s3.put_object(Bucket=bucket, Key=key, Body=b"pretransition-overwrite-g1")
    new_body = b"pretransition-overwrite-g2"
    new_md5 = md5_bytes(new_body)

    disc = daemon.client.discover(bucket=bucket, bucket_id=bucket_id, key=key)
    daemon.hooks.arm("pretransition")
    with ThreadPoolExecutor(max_workers=1) as pool:
        future = pool.submit(
            daemon.client.transition,
            bucket=bucket,
            bucket_id=bucket_id,
            key=key,
            target_class=COLD_CLASS,
            expected_mtime_ns=disc.mtime_ns,
        )
        daemon.hooks.wait_reached("pretransition")
        s3.put_object(Bucket=bucket, Key=key, Body=new_body)
        daemon.hooks.release("pretransition")
        resp = future.result(timeout=30)

    assert resp.outcome not in {"COMPLETED", "ALREADY_IN_TARGET", "NOT_FOUND"}
    assert_s3_object(s3, bucket, key, storage_class="STANDARD", md5_hex=new_md5)

    retry = daemon.client.transition(
        bucket=bucket,
        bucket_id=bucket_id,
        key=key,
        target_class=COLD_CLASS,
        expected_mtime_ns=disc.mtime_ns,
    )
    assert retry.outcome == "STALE"
    assert daemon.transition_event(retry.job_id)["decision"] == "pre_expected_mtime_mismatch"


def test_hostile_ceph_conf_overrides_apply_zero_timeouts(
    cluster, s3, bucket_factory, daemon_factory, tmp_path: Path
):
    run_dir = tmp_path / "zero-timeouts"
    run_dir.mkdir()
    hostile_conf = run_dir / "ceph.conf"
    log_dir = run_dir / "log"
    _write_hostile_ceph_conf(cluster.ceph_conf, hostile_conf, log_dir)

    daemon = daemon_factory(
        run_dir=run_dir,
        ceph_conf=str(hostile_conf),
        admin_socket_path=str(run_dir / "transition.asok"),
        rados_osd_op_timeout_seconds=0,
        rados_mon_op_timeout_seconds=0,
    )
    bucket, bucket_id = bucket_factory("none")
    key = "zero-timeout-object"
    s3.put_object(Bucket=bucket, Key=key, Body=b"zero-timeout-payload")

    disc = daemon.client.discover(bucket=bucket, bucket_id=bucket_id, key=key)
    assert disc.outcome == "DISCOVERED"
    assert disc.error_code == 0
    assert disc.present
    assert disc.id_tag_real
    assert disc.is_current
    assert disc.storage_class == "STANDARD"

    _assert_effective_ceph_config(cluster, daemon, 0, 0)
    assert list(log_dir.iterdir()) == []


def test_hostile_ceph_conf_overrides_apply_configured_timeouts(
    cluster, daemon_factory, tmp_path: Path
):
    run_dir = tmp_path / "configured-timeouts"
    run_dir.mkdir()
    hostile_conf = run_dir / "ceph.conf"
    log_dir = run_dir / "log"
    _write_hostile_ceph_conf(cluster.ceph_conf, hostile_conf, log_dir)

    daemon = daemon_factory(
        run_dir=run_dir,
        ceph_conf=str(hostile_conf),
        admin_socket_path=str(run_dir / "transition.asok"),
        rados_osd_op_timeout_seconds=7,
        rados_mon_op_timeout_seconds=9,
    )

    _assert_effective_ceph_config(cluster, daemon, 7, 9)
    assert list(log_dir.iterdir()) == []


def test_signal_mask_ignores_sighup_and_exits_cleanly_on_sigterm(
    s3, bucket_factory, daemon_factory
):
    daemon = daemon_factory()
    assert daemon.proc is not None
    pid = daemon.proc.pid

    bucket, bucket_id = bucket_factory("none")
    key = "signal-mask-object"
    s3.put_object(Bucket=bucket, Key=key, Body=b"signal-mask-payload")

    task_dir = Path(f"/proc/{pid}/task")
    status_files = sorted(task_dir.glob("*/status"))
    assert len(status_files) >= 2
    nonmain_count = 0
    for status_file in status_files:
        tid = int(status_file.parent.name)
        if tid == pid:
            continue
        nonmain_count += 1
        sigblk_line = next(
            line for line in status_file.read_text().splitlines() if line.startswith("SigBlk:")
        )
        sigblk_val = int(sigblk_line.split()[1], 16)
        assert (sigblk_val & 0x4003) == 0x4003, (
            f"thread {tid} missing SIGHUP/SIGINT/SIGTERM mask: SigBlk={sigblk_line!r}"
        )
    assert nonmain_count >= 1

    daemon.send_signal(signal.SIGHUP)
    wait_until(
        lambda: "SIGHUP ignored" in daemon.stderr_text(),
        timeout=5.0,
        description="SIGHUP ignored log line",
    )
    assert daemon.proc.poll() is None

    disc = daemon.client.discover(bucket=bucket, bucket_id=bucket_id, key=key)
    assert disc.outcome == "DISCOVERED"
    assert disc.error_code == 0
    assert disc.present
    assert disc.id_tag_real
    assert disc.is_current
    assert disc.storage_class == "STANDARD"

    rc = daemon.stop(sig=signal.SIGTERM)
    assert rc == 0
    assert any(ev.get("event") == "shutdown_clean" for ev in daemon.events())
