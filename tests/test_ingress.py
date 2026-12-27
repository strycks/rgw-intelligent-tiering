# SPDX-License-Identifier: LGPL-2.1-or-later
"""Cluster tests for rgw-tiering-ingress against dedicated temporary RADOS pools."""

import json
from pathlib import Path
import shutil
import signal
import socket
import subprocess
import tempfile
import time

import pytest

from daemon import wait_until
from pools import BOOTSTRAP_NUM_SHARDS, RadosPools, djb32
from sender_support import encode_access_event, send_datagram
from services import IngressProc


def test_datagrams_flush_restart_and_clean_sigterm(ingress_bin: Path, ingress_pools: RadosPools) -> None:
    run_dir = Path(tempfile.mkdtemp(prefix="ing-it-"))
    proc = IngressProc(ingress_bin, ingress_pools, run_dir, ingress_id=7)
    try:
        proc.start()
        pkt_a = encode_access_event(
            tenant="",
            bucket_instance="inst-1",
            bucket_name="bucket-1",
            object_name="alpha.txt",
        )
        pkt_b = encode_access_event(
            tenant="t1",
            bucket_instance="inst-2",
            bucket_name="bucket-2",
            object_name="beta.bin",
            kind="v",
            instance="ver123",
        )
        for _ in range(3):
            send_datagram(proc.socket_path, pkt_a)
        for _ in range(2):
            send_datagram(proc.socket_path, pkt_b)

        shard_a = djb32(b"alpha.txt") % BOOTSTRAP_NUM_SHARDS
        cnt_a = f".inst-1.0.7.{shard_a}"
        key_b = b"beta.bin\xffver123"
        shard_b = djb32(key_b) % BOOTSTRAP_NUM_SHARDS
        cnt_b = f"t1.inst-2.0.7.{shard_b}"

        wait_until(
            lambda: ingress_pools.get_omap(ingress_pools.counter_pool, cnt_a).get("alpha.txt") == "3"
            and ingress_pools.get_omap_bytes(ingress_pools.counter_pool, cnt_b).get(key_b) == b"2",
            timeout=15.0,
            description="initial counter flush",
        )

        # A committed counter can be visible before its schedule insert.
        def scheduled() -> bool:
            day = int(time.time()) // ingress_pools.day_seconds
            pool = ingress_pools.schedule_pool
            objects = set(ingress_pools.list_objects(pool))
            return all(
                any(
                    (oid := f"{d}.{suffix}") in objects
                    and ingress_pools.get_omap_bytes(pool, oid) == {key: b"1"}
                    for d in (day, day - 1)
                )
                for suffix, key in (
                    (f".inst-1.0.{shard_a}", b"alpha.txt"),
                    (f"t1.inst-2.0.{shard_b}", key_b),
                )
            )

        wait_until(scheduled, timeout=15, description="both schedule entries")

        rc = proc.stop(signal.SIGTERM)
        stdout = proc.stdout_text()
        stderr = proc.stderr_text()
        assert rc == 0, stderr
        assert "INGRESS_METRICS:" in stdout
        assert "Shutdown complete." in stdout
        assert "INGRESS_METRICS:" not in stderr
        assert "Shutdown complete." not in stderr
        assert "Starting rgw-tiering-ingress" in stderr
        assert f"Ingress service ready on socket: {proc.socket_path}" in stderr
        assert "Ingress service terminated cleanly." in stderr
        assert "Starting rgw-tiering-ingress" not in stdout
        assert "Ingress service ready on socket:" not in stdout
        assert "Ingress service terminated cleanly." not in stdout

        # Restart with the same ingress ID and confirm totals continue from persisted values.
        proc2 = IngressProc(ingress_bin, ingress_pools, run_dir, ingress_id=7)
        try:
            proc2.start()
            for _ in range(4):
                send_datagram(proc2.socket_path, pkt_a)
            wait_until(
                lambda: ingress_pools.get_omap(ingress_pools.counter_pool, cnt_a).get("alpha.txt") == "7",
                timeout=15.0,
                description="counter continuation after restart",
            )
            rc2 = proc2.stop(signal.SIGTERM)
            assert rc2 == 0, proc2.stderr_text()
        finally:
            proc2.cleanup()
    finally:
        proc.cleanup()
        shutil.rmtree(run_dir, ignore_errors=True)


def test_second_instance_refuses_to_start(ingress_bin: Path, ingress_pools: RadosPools) -> None:
    run_dir = Path(tempfile.mkdtemp(prefix="ing-lock-"))
    first = IngressProc(ingress_bin, ingress_pools, run_dir, ingress_id=8)
    second_dir = Path(tempfile.mkdtemp(prefix="ing-lock2-"))
    second = IngressProc(ingress_bin, ingress_pools, second_dir, ingress_id=8)
    try:
        first.start()
        # Point second instance at the same lock file.
        cfg = json.loads(second.config_path.read_text())
        cfg["lock_path"] = str(first.lock_path)
        second.config_path.write_text(json.dumps(cfg, indent=2))

        second.start(wait_ready=False)
        rc = second.wait(timeout=10.0)
        assert rc == 1
        assert "process lock acquisition failed" in second.stderr_text()

        assert first.stop(signal.SIGTERM) == 0
    finally:
        second.cleanup()
        first.cleanup()
        shutil.rmtree(run_dir, ignore_errors=True)
        shutil.rmtree(second_dir, ignore_errors=True)


def test_corrupt_tiering_mode_exits_2(ingress_bin: Path, ingress_pools: RadosPools) -> None:
    ingress_pools.set_omap(ingress_pools.state_pool, "tiering.mode", "day_seconds", "not-a-number", namespace="")
    run_dir = Path(tempfile.mkdtemp(prefix="ing-mode-"))
    proc = IngressProc(ingress_bin, ingress_pools, run_dir, ingress_id=9)
    try:
        proc.start(wait_ready=False)
        rc = proc.wait(timeout=10.0)
        assert rc == 2, proc.stderr_text()
        assert "tiering mode corrupt" in proc.stderr_text()
    finally:
        proc.cleanup()
        shutil.rmtree(run_dir, ignore_errors=True)


def test_deleted_bucket_produces_no_counter_write(ingress_bin: Path, ingress_pools: RadosPools) -> None:
    ingress_pools.set_bucket_control(
        tenant="",
        bucket_instance="del-inst",
        bucket_name="del-bucket",
        status="DELETED",
        deleted_day=20000,
    )
    run_dir = Path(tempfile.mkdtemp(prefix="ing-del-"))
    proc = IngressProc(ingress_bin, ingress_pools, run_dir, ingress_id=10)
    try:
        proc.start()
        pkt = encode_access_event(
            tenant="",
            bucket_instance="del-inst",
            bucket_name="del-bucket",
            object_name="gone.txt",
        )
        for _ in range(3):
            send_datagram(proc.socket_path, pkt)

        packet = encode_access_event(
            tenant="", bucket_instance="live", bucket_name="active", object_name="sentinel"
        )
        send_datagram(proc.socket_path, packet)
        shard = djb32(b"sentinel") % BOOTSTRAP_NUM_SHARDS
        counter = f".live.0.10.{shard}"
        proc.drain_until_counted(
            lambda: ingress_pools.get_omap(ingress_pools.counter_pool, counter) == {"sentinel": "1"}
        )
        assert '"dropped_deltas_deleted_bucket":3' in proc.stdout_text()
        assert "INGRESS_METRICS:" not in proc.stderr_text()
        assert ingress_pools.list_objects(ingress_pools.counter_pool) == [counter]
        schedule, = ingress_pools.list_objects(ingress_pools.schedule_pool)
        assert schedule.endswith(f"..live.0.{shard}")
    finally:
        proc.cleanup()
        shutil.rmtree(run_dir, ignore_errors=True)

@pytest.mark.parametrize(
    "args, code, message",
    [
        (["-h"], 0, "Usage of"),
        (["--help"], 0, "Usage of"),
        (["--timeout", "1s"], 2, "flag provided but not defined"),
        (["-config"], 2, "flag needs an argument"),
        (["--config="], 1, "flag is required"),
        (["-config", "/dev/null"], 1, "failed to load config"),
        (["-config=/dev/null", "--", "-h"], 1, "failed to load config"),
        (["--config=/dev/null", "arg", "-h"], 1, "failed to load config"),
    ],
)
def test_ingress_flags(ingress_bin: Path, args: list[str], code: int, message: str) -> None:
    result = subprocess.run([ingress_bin, *args], text=True, capture_output=True, timeout=5)
    assert result.returncode == code, result.stderr
    assert message in result.stderr


def test_sigterm_drains_active_counters(ingress_bin: Path, ingress_pools: RadosPools) -> None:
    with tempfile.TemporaryDirectory(prefix="ing-drain-") as directory:
        proc = IngressProc(ingress_bin, ingress_pools, Path(directory))
        cfg = json.loads(proc.config_path.read_text())
        cfg["flush_interval_ms"] = 120000
        proc.config_path.write_text(json.dumps(cfg))
        try:
            proc.start()
            packet = encode_access_event(
                tenant="", bucket_instance="inst", bucket_name="bucket", object_name="pending"
            )
            for _ in range(3):
                send_datagram(proc.socket_path, packet)
            wait_until(
                lambda: any(
                    '"valid_events":3,' in line and '"active_keys":1,' in line
                    for line in proc.stdout_text().splitlines()
                ),
                timeout=25,
                description="accepted events in the active batch",
            )
            assert ingress_pools.list_objects(ingress_pools.counter_pool) == []
            first_day = int(time.time()) // ingress_pools.day_seconds
            assert proc.stop() == 0, proc.stderr_text()
            shard = djb32(b"pending") % BOOTSTRAP_NUM_SHARDS
            counter = f".inst.0.7.{shard}"
            assert ingress_pools.list_objects(ingress_pools.counter_pool) == [counter]
            assert ingress_pools.get_omap(ingress_pools.counter_pool, counter) == {"pending": "3"}
            schedules = ingress_pools.list_objects(ingress_pools.schedule_pool)
            assert len(schedules) == 1
            assert schedules[0] in {
                f"{day}..inst.0.{shard}"
                for day in (first_day, int(time.time()) // ingress_pools.day_seconds)
            }
            assert ingress_pools.get_omap(ingress_pools.schedule_pool, schedules[0]) == {"pending": "1"}
        finally:
            proc.cleanup()


def test_sigterm_during_unreachable_startup(ingress_bin: Path, ingress_pools: RadosPools) -> None:
    with tempfile.TemporaryDirectory(prefix="ing-start-") as directory, socket.socket() as port:
        port.bind(("127.0.0.1", 0))
        conf = Path(directory) / "unreachable.conf"
        conf.write_text(f"[global]\nmon host = 127.0.0.1:{port.getsockname()[1]}\nauth supported = none\n")
        proc = IngressProc(ingress_bin, ingress_pools, Path(directory))
        cfg = json.loads(proc.config_path.read_text())
        cfg.update(ceph_conf=str(conf), rados_mon_op_timeout_seconds=30)
        proc.config_path.write_text(json.dumps(cfg))
        try:
            proc.start(wait_ready=False)
            assert proc.proc is not None
            tasks = Path(f"/proc/{proc.proc.pid}/task")
            # Wait for librados threads in addition to main and the startup signal waiter.
            wait_until(lambda: proc.lock_path.exists() and len(list(tasks.iterdir())) > 2,
                       timeout=5, description="RADOS connection attempt")
            assert not proc.socket_path.exists()
            assert proc.stop(timeout=2) == -signal.SIGTERM, proc.stderr_text()
        finally:
            proc.cleanup()
