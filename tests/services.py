# SPDX-License-Identifier: LGPL-2.1-or-later
"""Process handles, configuration and RGW setup shared by cluster tests."""

import json
import os
import re
import signal
import subprocess
import time
import uuid
from dataclasses import dataclass
from pathlib import Path
from typing import Any

import pytest
from binaries import binary
from daemon import DaemonHandle, wait_until
from pools import BOOTSTRAP_NUM_SHARDS, RadosPools, djb32
from sender_support import TARGET, bucket, installed, receipts


class IngressProc:
    def __init__(
        self,
        binary: Path,
        pools: RadosPools,
        run_dir: Path,
        ingress_id: int = 7,
        *,
        socket_path: Path | None = None,
    ) -> None:
        self.binary = binary
        self.pools = pools
        self.run_dir = run_dir
        self.socket_path = socket_path or run_dir / "access.sock"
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
        self._stdout_f = self.stdout_path.open("ab")
        self._stderr_f = self.stderr_path.open("ab")
        offset = self._stderr_f.tell()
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
            with self.stderr_path.open("rb") as log:
                log.seek(offset)
                current = log.read().decode(errors="replace")
            if f"Ingress service ready on socket: {self.socket_path}" not in current:
                return False
            mode = f"DaySeconds: {self.pools.day_seconds}, Namespace: {self.pools.namespace})"
            assert any(
                "Starting rgw-tiering-ingress" in line and mode in line
                for line in current.splitlines()
            ), current
            return True

        wait_until(ready, timeout=timeout, description="ingress ready log")

    def stdout_text(self) -> str:
        if not self.stdout_path.exists():
            return ""
        return self.stdout_path.read_text(errors="replace")

    def stderr_text(self) -> str:
        if not self.stderr_path.exists():
            return ""
        return self.stderr_path.read_text(errors="replace")

    def drain_until_counted(self, sentinel_counted):
        """A single ordered receiver dispatches every prior packet before the sentinel."""
        wait_until(sentinel_counted, timeout=8, interval=0.1, description="sentinel counter")
        assert self.stop() == 0, self.stderr_text()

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
def ingress_bin() -> Path:
    return binary("INGRESS_BIN", "ingress", "rgw-tiering-ingress")


@pytest.fixture(scope="session")
def agent_bin():
    return binary("AGENT_BIN", "agent", "rgw-tiering-agent")


def base_config():
    return {
        "ceph_conf": "/dev/null",
        "keyring_path": "/dev/null",
        "ceph_identity": "client.test",
        "state_pool": "state",
        "schedule_pool": "schedule",
        "counter_pool": "counter",
        "control_pool": "control",
        "ingress_ids_file": "/dev/null",
        "transition_socket": "/socket",
        "policy": {
            "ewma_alpha": 0.5,
            "defer_days": 1,
            "max_eval_horizon_days": 30,
            "tiers": [
                {"storage_class": "STANDARD", "min_score": 1},
                {"storage_class": "COLD", "min_score": 0},
            ],
        },
    }


@pytest.fixture
def agent_config(cluster, ingress_pools, tmp_path):
    pools = ingress_pools
    ids = tmp_path / "ids"
    ids.write_text("1\n2\n")
    config = base_config()
    config.update(
        ceph_conf=str(pools.conf),
        keyring_path=str(cluster.keyring),
        ceph_identity="client.admin",
        base_namespace=pools.base_namespace,
        state_pool=pools.state_pool,
        control_pool=pools.control_pool,
        counter_pool=pools.counter_pool,
        schedule_pool=pools.schedule_pool,
        ingress_ids_file=str(ids),
        close_grace_ms=1000,
        scheduler_tick_ms=200,
        schedule_reap_queue_capacity=64,
    )
    path = tmp_path / "agent.json"
    path.write_text(json.dumps(config))
    return path


def invoke(binary, path, *args, compare=False):
    def run(program):
        result = subprocess.run(
            [program, *args, "--config", path],
            capture_output=True,
            text=True,
            check=False,
            timeout=30,
        )
        assert result.returncode == 0, (result.stdout, result.stderr)
        return result.stdout

    out = run(binary)
    if compare and (reference := os.environ.get("GO_AGENT_BIN")):
        expected = run(reference)
        if args[0] == "reconcile":
            # Only the wall clock differs between consecutive hint logs.
            stamp = r'^\{"ts":"\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d(?:\.\d{1,9})?Z",'
            assert re.sub(stamp, "{", out, flags=re.MULTILINE) == re.sub(
                stamp, "{", expected, flags=re.MULTILINE
            )
        else:
            assert out == expected
    return [json.loads(line) for line in out.splitlines()]


@dataclass
class Chain:
    """One tracked bucket and a private ingress. Run agent commands at explicit day boundaries."""

    s3: Any
    bucket: str
    instance: str
    pools: RadosPools
    daemon: DaemonHandle
    ingress: IngressProc
    agent_bin: Path
    config: Path

    @property
    def today(self):
        return int(time.time()) // self.pools.day_seconds

    def fresh_day(self):
        """Reserve enough of the current day to issue a burst and observe its flush."""
        seconds = self.pools.day_seconds
        wait_until(
            lambda: time.time() % seconds < seconds / 2,
            timeout=seconds,
            interval=0.1,
            description="first half of a day",
        )
        return self.today

    def wait_closed(self, day):
        """Wait through the configured grace period before a closed-day scan."""
        seconds = self.pools.day_seconds
        grace = json.loads(self.config.read_text())["close_grace_ms"] // 1000
        target = (day + 1) * seconds + grace
        wait_until(
            lambda: time.time() >= target,
            timeout=max(0, target - time.time()) + 2,
            interval=0.1,
            description=f"day {day} to close",
        )

    def agent(self, *args):
        return invoke(self.agent_bin, self.config, *args)

    def key_args(self, key: bytes):
        return ("--bucket-instance", self.instance, "--key-hex", key.hex())

    def inspect(self, key: bytes):
        (result,) = self.agent("inspect", *self.key_args(key))
        return result

    def counter(self, key: bytes):
        """Read the single ingress counter, distinguishing absence from zero."""
        oid = f".{self.instance}.0.1.{djb32(key) % BOOTSTRAP_NUM_SHARDS}"
        raw = self.pools.get_omap_bytes(self.pools.counter_pool, oid).get(key)
        return None if raw is None else int(raw)

    def drain_ingress(self):
        """Flush and stop ingress after sequential requests on chain.s3 only.

        The sentinel orders sends from one request at a time on that client.
        For parallel requests, wait for exact counts with wait_count() instead.
        """
        name = "sentinel-" + uuid.uuid4().hex
        response = self.s3.put_object(Bucket=self.bucket, Key=name, Body=b"sentinel")
        key = name.encode()
        version = response.get("VersionId")
        if version and version != "null":
            key += b"\xff" + version.encode()
        self.ingress.drain_until_counted(lambda: self.counter(key) == 1)

    def wait_count(self, key: bytes, count: int):
        wait_until(
            lambda: self.counter(key) == count,
            timeout=8,
            interval=0.1,
            description=f"counter {key!r} to reach {count}",
        )


@pytest.fixture(scope="module")
def chain_socket(cluster, tmp_path_factory, s3):
    # RGW watches the script asynchronously. Keep its paths stable across restarts.
    with installed(cluster, tmp_path_factory.mktemp("chain"), receipt_client=s3) as path:
        yield path


@pytest.fixture
def chain(
    request,
    cluster,
    s3,
    chain_socket,
    ingress_pools,
    ingress_bin,
    agent_bin,
    agent_config,
    daemon_factory,
):
    """Set mode before starting ingress. Indirect parameters override the ten-second day."""
    pools = ingress_pools
    pools.day_seconds = getattr(request, "param", 10)
    daemon = daemon_factory(allowed_placement_ids=[TARGET])
    config = json.loads(agent_config.read_text())
    config.update(transition_socket=str(daemon.socket_path), gc_spread_days=1)
    Path(config["ingress_ids_file"]).write_text("1\n")
    agent_config.write_text(json.dumps(config))
    invoke(agent_bin, agent_config, "mode", "set", "--day-seconds", str(pools.day_seconds))
    directory = agent_config.parent
    ingress = IngressProc(ingress_bin, pools, directory, ingress_id=1, socket_path=chain_socket)
    with bucket(cluster, s3) as (name, instance):
        try:
            ingress.start()
            with receipts(s3, chain_socket):
                yield Chain(s3, name, instance, pools, daemon, ingress, agent_bin, agent_config)
            assert ingress.stop() == 0, ingress.stderr_text()
        finally:
            ingress.cleanup()
