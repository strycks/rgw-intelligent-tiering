# SPDX-License-Identifier: LGPL-2.1-or-later
"""Cluster tests for rgw-tiering-ingress against dedicated temporary RADOS pools."""

from collections.abc import Iterator
from dataclasses import dataclass
import json
import os
from pathlib import Path
import shutil
import signal
import socket
import struct
import subprocess
import tempfile
import time
import uuid

import pytest

from daemon import wait_until

MAGIC = b"RGWA"
VERSION = 1
FLAGS = 0
BOOTSTRAP_NUM_SHARDS = 65536


def djb32(data: bytes) -> int:
    h = 5381
    for b in data:
        h = (h * 33 + b) & 0xFFFFFFFF
    return h


def encode_access_event(
    *,
    tenant: str,
    bucket_instance: str,
    bucket_name: str,
    object_name: str,
    kind: str = "u",
    instance: str = "",
) -> bytes:
    def lp(s: str) -> bytes:
        raw = s.encode("utf-8")
        return struct.pack(">I", len(raw)) + raw

    payload = (
        lp(tenant)
        + lp(bucket_instance)
        + lp(bucket_name)
        + lp(object_name)
        + kind.encode("ascii")
        + lp(instance)
    )
    return MAGIC + bytes([VERSION, FLAGS, 0, 0]) + struct.pack(">I", len(payload)) + payload


def send_datagram(socket_path: Path, packet: bytes) -> None:
    sock = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
    try:
        sock.sendto(packet, str(socket_path))
    finally:
        sock.close()


def find_ingress_binary() -> Path:
    env_bin = os.environ.get("INGRESS_BIN")
    if env_bin:
        return Path(env_bin)
    repo_root = Path(__file__).resolve().parent.parent
    candidates = [
        repo_root / "build-debug" / "ingress" / "rgw-tiering-ingress",
        repo_root / "build-release" / "ingress" / "rgw-tiering-ingress",
        Path("/ceph/build/bin/rgw-tiering-ingress"),
    ]
    for path in candidates:
        if path.is_file() and os.access(path, os.X_OK):
            return path
    raise RuntimeError(
        "rgw-tiering-ingress binary not found; build it or set INGRESS_BIN"
    )


def find_ceph_tools(conf: Path) -> tuple[Path, Path]:
    ceph_build = Path(os.environ.get("CEPH_BUILD", str(conf.parent)))
    bin_dir = ceph_build / "bin"
    ceph_bin = bin_dir / "ceph"
    rados_bin = bin_dir / "rados"
    if ceph_bin.is_file() and rados_bin.is_file():
        return ceph_bin, rados_bin
    sys_ceph = shutil.which("ceph")
    sys_rados = shutil.which("rados")
    if sys_ceph and sys_rados:
        return Path(sys_ceph), Path(sys_rados)
    raise RuntimeError(f"ceph/rados binaries not found near {bin_dir} or on PATH")


@dataclass
class RadosPools:
    conf: Path
    ceph_bin: Path
    rados_bin: Path
    lib_dir: Path
    state_pool: str
    control_pool: str
    counter_pool: str
    schedule_pool: str
    base_namespace: str
    day_seconds: int = 86400

    @property
    def namespace(self) -> str:
        return f"{self.base_namespace}-d{self.day_seconds}"

    def _env(self) -> dict[str, str]:
        env = dict(os.environ)
        if self.lib_dir.is_dir():
            existing = env.get("LD_LIBRARY_PATH", "")
            env["LD_LIBRARY_PATH"] = f"{self.lib_dir}:{existing}" if existing else str(self.lib_dir)
        return env

    def ceph(self, *args: str, check: bool = True) -> subprocess.CompletedProcess[str]:
        cmd = [str(self.ceph_bin), "-c", str(self.conf), *args]
        return subprocess.run(cmd, env=self._env(), text=True, capture_output=True, check=check)

    def rados(self, *args: str, check: bool = True) -> subprocess.CompletedProcess[str]:
        cmd = [str(self.rados_bin), "-c", str(self.conf), *args]
        return subprocess.run(cmd, env=self._env(), text=True, capture_output=True, check=check)

    def list_objects(self, pool: str, namespace: str | None = None) -> list[str]:
        ns = self.namespace if namespace is None else namespace
        args = ["-p", pool]
        if ns:
            args.extend(["-N", ns])
        args.append("ls")
        res = self.rados(*args)
        return [line for line in res.stdout.splitlines() if line]

    def get_omap_bytes(self, pool: str, oid: str, namespace: str | None = None) -> dict[bytes, bytes]:
        ns = self.namespace if namespace is None else namespace
        args = [str(self.rados_bin), "-c", str(self.conf), "-p", pool]
        if ns:
            args.extend(["-N", ns])
        args.extend(["listomapvals", oid])
        res = subprocess.run(args, env=self._env(), capture_output=True, check=False)
        if res.returncode != 0:
            return {}
        lines = iter(res.stdout.splitlines())

        def hex_dump(header: bytes) -> bytes:
            # A dump line is the offset, the bytes, and the text between bars. The end offset and
            # an empty line follow the dump.
            size = int(header.split(b"(", 1)[1].split()[0])
            data = bytearray()
            for line in lines:
                if not line:
                    break
                data.extend(int(tok, 16) for tok in line.split(b"|", 1)[0].split()[1:])
            assert len(data) == size, (header, bytes(data))
            return bytes(data)

        out: dict[bytes, bytes] = {}
        for line in lines:
            # Keys with unprintable bytes are dumped like values.
            key = hex_dump(line) if line.startswith(b"key (") else line
            out[key] = hex_dump(next(lines))
        return out

    def get_omap(self, pool: str, oid: str, namespace: str | None = None) -> dict[str, str]:
        return {
            k.decode("utf-8", errors="replace"): v.decode("utf-8", errors="replace")
            for k, v in self.get_omap_bytes(pool, oid, namespace).items()
        }

    def set_omap(self, pool: str, oid: str, key: str, value: str, namespace: str | None = None) -> None:
        ns = self.namespace if namespace is None else namespace
        args = ["-p", pool]
        if ns:
            args.extend(["-N", ns])
        args.extend(["setomapval", oid, key, value])
        self.rados(*args)

    def set_bucket_control(
        self,
        *,
        tenant: str,
        bucket_instance: str,
        bucket_name: str,
        shard_version: int = 0,
        num_shards: int = BOOTSTRAP_NUM_SHARDS,
        status: str = "ACTIVE",
        target_num_shards: int = BOOTSTRAP_NUM_SHARDS,
        deleted_day: int | None = None,
    ) -> None:
        oid = f"{tenant}.{bucket_instance}"
        self.set_omap(self.control_pool, oid, "bucket_name", bucket_name)
        self.set_omap(self.control_pool, oid, "shard_version", str(shard_version))
        self.set_omap(self.control_pool, oid, "num_shards", str(num_shards))
        self.set_omap(self.control_pool, oid, "reshard_status", status)
        self.set_omap(self.control_pool, oid, "target_num_shards", str(target_num_shards))
        if deleted_day is not None:
            self.set_omap(self.control_pool, oid, "deleted_day", str(deleted_day))


class IngressProc:
    def __init__(self, binary: Path, pools: RadosPools, run_dir: Path, ingress_id: int = 7) -> None:
        self.binary = binary
        self.pools = pools
        self.run_dir = run_dir
        self.socket_path = run_dir / "access.sock"
        self.lock_path = run_dir / "ingress.lock"
        self.id_file = run_dir / "ingress-id"
        self.config_path = run_dir / "ingress.json"
        self.stdout_path = run_dir / "stdout.log"
        self.stderr_path = run_dir / "stderr.log"

        self.id_file.write_text(f"{ingress_id}\n")
        cfg = {
            "ingress_id_file": str(self.id_file),
            "socket_path": str(self.socket_path),
            "lock_path": str(self.lock_path),
            "worker_shard_cnt": 2,
            "flush_interval_ms": 100,
            "shutdown_grace_ms": 10000,
            "ceph_cluster": "ceph",
            "ceph_conf": str(pools.conf),
            "state_pool": pools.state_pool,
            "control_pool": pools.control_pool,
            "counter_pool": pools.counter_pool,
            "schedule_pool": pools.schedule_pool,
            "base_namespace": pools.base_namespace,
        }
        self.config_path.write_text(json.dumps(cfg, indent=2))
        self.proc: subprocess.Popen[bytes] | None = None
        self._stdout_f = None
        self._stderr_f = None

    def _env(self) -> dict[str, str]:
        env = dict(os.environ)
        if self.pools.lib_dir.is_dir():
            existing = env.get("LD_LIBRARY_PATH", "")
            env["LD_LIBRARY_PATH"] = (
                f"{self.pools.lib_dir}:{existing}" if existing else str(self.pools.lib_dir)
            )
        return env

    def start(self, *, wait_ready: bool = True, timeout: float = 20.0) -> None:
        self._stdout_f = self.stdout_path.open("wb")
        self._stderr_f = self.stderr_path.open("wb")
        self.proc = subprocess.Popen(
            [str(self.binary), "--config", str(self.config_path)],
            stdout=self._stdout_f,
            stderr=self._stderr_f,
            env=self._env(),
        )
        if not wait_ready:
            return

        def ready() -> bool:
            assert self.proc is not None
            if self.proc.poll() is not None:
                raise RuntimeError(
                    f"ingress exited early rc={self.proc.returncode}: {self.stderr_text()}"
                )
            return f"Ingress service ready on socket: {self.socket_path}" in self.stderr_text()

        wait_until(ready, timeout=timeout, description="ingress ready log")

    def stderr_text(self) -> str:
        if not self.stderr_path.exists():
            return ""
        return self.stderr_path.read_text(errors="replace")

    def stop(self, sig: int = signal.SIGTERM, timeout: float = 20.0) -> int:
        assert self.proc is not None
        if self.proc.poll() is None:
            self.proc.send_signal(sig)
            self.proc.wait(timeout=timeout)
        rc = self.proc.returncode
        self.close_logs()
        return rc

    def wait(self, timeout: float = 20.0) -> int:
        assert self.proc is not None
        rc = self.proc.wait(timeout=timeout)
        self.close_logs()
        return rc

    def close_logs(self) -> None:
        if self._stdout_f is not None:
            self._stdout_f.close()
            self._stdout_f = None
        if self._stderr_f is not None:
            self._stderr_f.close()
            self._stderr_f = None

    def cleanup(self) -> None:
        try:
            if self.proc is not None and self.proc.poll() is None:
                self.proc.kill()
                self.proc.wait(timeout=10)
        finally:
            self.close_logs()


@pytest.fixture
def ingress_pools() -> Iterator[RadosPools]:
    conf_str = os.environ.get("TIERING_TEST_CONF") or os.environ.get("CEPH_CONF")
    conf = Path(conf_str) if conf_str else Path("/ceph/build/ceph.conf")
    if not conf.is_file():
        pytest.skip(f"Ceph conf not found at {conf}")

    ceph_bin, rados_bin = find_ceph_tools(conf)
    lib_dir = conf.parent / "lib"
    tag = uuid.uuid4().hex[:10]
    pools = RadosPools(
        conf=conf,
        ceph_bin=ceph_bin,
        rados_bin=rados_bin,
        lib_dir=lib_dir,
        state_pool=f"it-in-{tag}-state",
        control_pool=f"it-in-{tag}-control",
        counter_pool=f"it-in-{tag}-cnt",
        schedule_pool=f"it-in-{tag}-sched",
        base_namespace=f"in-{tag}",
    )
    created: list[str] = []
    try:
        for pool in (pools.state_pool, pools.control_pool, pools.counter_pool, pools.schedule_pool):
            pools.ceph("osd", "pool", "create", pool, "4", "4")
            pools.ceph("osd", "pool", "application", "enable", pool, "rados")
            created.append(pool)
        yield pools
    finally:
        for pool in created:
            pools.ceph("osd", "pool", "delete", pool, pool, "--yes-i-really-really-mean-it", check=False)


@pytest.fixture
def ingress_bin() -> Path:
    return find_ingress_binary()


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
        assert rc == 0, proc.stderr_text()
        assert "Ingress service terminated cleanly." in proc.stderr_text()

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

        # Allow multiple flush intervals so the deleted bucket is resolved and dropped.
        time.sleep(0.5)
        rc = proc.stop(signal.SIGTERM)
        assert rc == 0, proc.stderr_text()
        assert '"dropped_deltas_deleted_bucket":3' in proc.stderr_text()
        assert ingress_pools.list_objects(ingress_pools.counter_pool) == []
        assert ingress_pools.list_objects(ingress_pools.schedule_pool) == []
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
                    for line in proc.stderr_text().splitlines()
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
