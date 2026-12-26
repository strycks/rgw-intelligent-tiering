# SPDX-License-Identifier: LGPL-2.1-or-later
"""Subprocess, RADOS-key and timing helpers shared by agent cluster tests."""

from collections.abc import Callable, Iterator
from contextlib import contextmanager
from datetime import datetime
import json
import os
from pathlib import Path
import re
import signal
import socket
import subprocess
import time
from typing import Any

import pytest

from binaries import ROOT, binary
from daemon import wait_until
from pools import BOOTSTRAP_NUM_SHARDS, RadosPools, djb32


def write_config(base_path: Path, out_path: Path, **overrides: Any) -> Path:
    cfg = json.loads(base_path.read_text())
    cfg.update(overrides)
    out_path.write_text(json.dumps(cfg, indent=2))
    return out_path


def key_shard(key: bytes, num_shards: int = BOOTSTRAP_NUM_SHARDS) -> int:
    return djb32(key) % num_shards


def schedule_oid(
    day: int, instance: str, shard: int, *, shard_version: int = 0, tenant: str = ""
) -> str:
    return f"{day}.{tenant}.{instance}.{shard_version}.{shard}"


def state_oid(instance: str, shard: int, *, shard_version: int = 0, tenant: str = "") -> str:
    return f"{tenant}.{instance}.{shard_version}.{shard}"


def counter_oid(
    instance: str, ingress_id: int, shard: int, *, shard_version: int = 0, tenant: str = ""
) -> str:
    return f"{tenant}.{instance}.{shard_version}.{ingress_id}.{shard}"


def object_exists(
    pools: RadosPools, pool: str, oid: str, namespace: str | None = None
) -> bool:
    ns = pools.namespace if namespace is None else namespace
    args = ["-p", pool]
    if ns:
        args.extend(["-N", ns])
    args.extend(["stat", oid])
    res = pools.rados(*args, check=False)
    if res.returncode == 0:
        return True
    if "No such file or directory" in res.stderr:
        return False
    raise RuntimeError(f"stat {pool}/{oid} failed: {res.stderr}")


def rm_omap_key(
    pools: RadosPools, pool: str, oid: str, key: str, namespace: str | None = None
) -> None:
    ns = pools.namespace if namespace is None else namespace
    args = ["-p", pool]
    if ns:
        args.extend(["-N", ns])
    args.extend(["rmomapkey", oid, key])
    res = pools.rados(*args, check=False)
    if res.returncode == 0:
        return
    if "No such file or directory" in res.stderr:
        return
    if not object_exists(pools, pool, oid, ns):
        return
    if key.encode() not in pools.get_omap_bytes(pool, oid, ns):
        return
    raise RuntimeError(f"rmomapkey {pool}/{oid} {key!r} failed: {res.stderr}")


def parse_iso_ms(ts: str) -> int:
    s = ts.replace("Z", "+00:00")
    match = re.fullmatch(
        r"(\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2})(?:\.(\d+))?([+-]\d{2}:\d{2})", s
    )
    if match is None:
        raise ValueError(f"unexpected timestamp format: {ts!r}")
    frac = (match.group(2) or "")[:6].ljust(6, "0")
    dt = datetime.fromisoformat(f"{match.group(1)}.{frac}{match.group(3)}")
    return int(dt.timestamp() * 1000)


def find_key_for_shard(
    prefix: str,
    target_shard: int,
    *,
    after_key: str = "",
    num_shards: int = BOOTSTRAP_NUM_SHARDS,
) -> str:
    idx = 1
    while True:
        candidate = f"{prefix}_{idx}"
        if candidate > after_key and key_shard(candidate.encode(), num_shards) == target_shard:
            return candidate
        idx += 1


def find_keys_by_parity(
    prefix: str,
    parity: int,
    count: int,
    *,
    num_shards: int = BOOTSTRAP_NUM_SHARDS,
) -> list[str]:
    found: list[str] = []
    idx = 0
    while len(found) < count:
        candidate = f"{prefix}_{idx}"
        if key_shard(candidate.encode(), num_shards) % 2 == parity:
            found.append(candidate)
        idx += 1
    return found


def has_schedule_key(
    pools: RadosPools, day: int, instance: str, key: bytes, *, num_shards: int = BOOTSTRAP_NUM_SHARDS
) -> bool:
    oid = schedule_oid(day, instance, key_shard(key, num_shards))
    return key in pools.get_omap_bytes(pools.schedule_pool, oid)


def schedule_days_for_key(
    pools: RadosPools, instance: str, key: bytes, *, num_shards: int = BOOTSTRAP_NUM_SHARDS
) -> list[int]:
    shard = key_shard(key, num_shards)
    suffix = f"..{instance}.0.{shard}"
    days: list[int] = []
    for oid in pools.list_objects(pools.schedule_pool):
        if not oid.endswith(suffix):
            continue
        day_str = oid.split(".", 1)[0]
        if day_str.isdigit() and key in pools.get_omap_bytes(pools.schedule_pool, oid):
            days.append(int(day_str))
    days.sort()
    return days


def closed_day(ts_sec: float, close_grace_ms: int, day_seconds: int) -> int:
    return int((ts_sec - close_grace_ms / 1000.0) // day_seconds) - 1


@contextmanager
def hold_unix_connections(
    sock_path: Path, count: int, *, after_each: Callable[[int], None] | None = None
) -> Iterator[None]:
    """Hold idle stream connections open so a small daemon fills its accept queue."""
    sockets: list[socket.socket] = []
    try:
        for idx in range(count):
            sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            sock.settimeout(10.0)
            sock.connect(str(sock_path))
            sockets.append(sock)
            if after_each is not None:
                after_each(idx + 1)
        yield
    finally:
        for sock in sockets:
            sock.close()


class AgentCommand:
    """Wraps a short-lived eval/once subprocess so teardown always kills and reaps it."""

    def __init__(self, proc: subprocess.Popen[str]) -> None:
        self.proc = proc

    def communicate(self, timeout: float = 30.0) -> tuple[str, str]:
        return self.proc.communicate(timeout=timeout)

    def kill_and_reap(self) -> None:
        if self.proc.poll() is None:
            self.proc.kill()
        try:
            self.proc.wait(timeout=10)
        finally:
            if self.proc.stdout is not None:
                self.proc.stdout.close()
            if self.proc.stderr is not None:
                self.proc.stderr.close()


@contextmanager
def run_agent_cmd(
    binary: Path,
    args: list[str],
    *,
    env: dict[str, str] | None = None,
    stdout_path: Path | None = None,
) -> Iterator[AgentCommand]:
    merged_env = dict(os.environ)
    if env:
        merged_env.update(env)
    stdout_f = stdout_path.open("w") if stdout_path is not None else None
    proc = subprocess.Popen(
        [str(binary), *args],
        stdout=stdout_f if stdout_f is not None else subprocess.PIPE,
        stderr=subprocess.PIPE,
        env=merged_env,
        text=True,
    )
    handle = AgentCommand(proc)
    try:
        yield handle
    finally:
        try:
            handle.kill_and_reap()
        finally:
            if stdout_f is not None:
                stdout_f.close()


class AgentProc:
    """Runs `rgw-tiering-agent run` with log capture and deterministic handle-based cleanup."""

    def __init__(
        self,
        binary: Path,
        config_path: Path,
        run_dir: Path,
        *,
        name: str = "agent",
        env: dict[str, str] | None = None,
    ) -> None:
        self.binary = binary
        self.config_path = config_path
        self.run_dir = run_dir
        self.stdout_path = run_dir / f"{name}.out"
        self.stderr_path = run_dir / f"{name}.err"
        self.env = env
        self.proc: subprocess.Popen[bytes] | None = None
        self._stdout_f: Any = None
        self._stderr_f: Any = None

    def start(self, *, wait_startup: bool = True, timeout: float = 20.0) -> None:
        self._stdout_f = self.stdout_path.open("wb")
        self._stderr_f = self.stderr_path.open("wb")
        merged_env = dict(os.environ)
        if self.env:
            merged_env.update(self.env)
        self.proc = subprocess.Popen(
            [str(self.binary), "run", "--config", str(self.config_path)],
            stdout=self._stdout_f,
            stderr=self._stderr_f,
            env=merged_env,
        )
        if wait_startup:
            self.wait_event(
                lambda ev: ev.get("event") == "startup",
                timeout=timeout,
                description="agent startup event",
            )

    def raw_lines(self) -> list[str]:
        if not self.stdout_path.exists():
            return []
        return [
            line
            for line in self.stdout_path.read_text(errors="replace").splitlines()
            if line.strip()
        ]

    def events(self) -> list[dict[str, Any]]:
        out: list[dict[str, Any]] = []
        for line in self.raw_lines():
            try:
                doc = json.loads(line)
            except json.JSONDecodeError:
                continue
            if isinstance(doc, dict):
                out.append(doc)
        return out

    def job_events(self, key_hex: str | None = None) -> list[dict[str, Any]]:
        return [
            ev
            for ev in self.events()
            if ev.get("event") == "job" and (key_hex is None or ev.get("key_hex") == key_hex)
        ]

    def metrics_events(self) -> list[dict[str, Any]]:
        return [ev for ev in self.events() if ev.get("event") == "metrics"]

    def stderr_text(self) -> str:
        if not self.stderr_path.exists():
            return ""
        return self.stderr_path.read_text(errors="replace")

    def wait_event(
        self,
        predicate: Callable[[dict[str, Any]], bool],
        *,
        timeout: float = 30.0,
        interval: float = 0.05,
        description: str = "agent event",
    ) -> dict[str, Any]:
        found: list[dict[str, Any]] = []

        def check() -> bool:
            for ev in self.events():
                if predicate(ev):
                    found.append(ev)
                    return True
            if self.proc is not None and self.proc.poll() is not None:
                raise RuntimeError(
                    f"agent exited early rc={self.proc.returncode}: "
                    f"stdout={self.stdout_path.read_text(errors='replace')} "
                    f"stderr={self.stderr_text()}"
                )
            return False

        wait_until(check, timeout=timeout, interval=interval, description=description)
        return found[0]

    def is_running(self) -> bool:
        return self.proc is not None and self.proc.poll() is None

    def stop(self, sig: int = signal.SIGTERM, timeout: float = 30.0) -> int:
        assert self.proc is not None
        if self.proc.poll() is None:
            self.proc.send_signal(sig)
            self.proc.wait(timeout=timeout)
        rc = self.proc.returncode
        self._close_logs()
        return rc

    def _close_logs(self) -> None:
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
            self._close_logs()


@pytest.fixture(scope="session")
def agent_testhooks_bin() -> Path:
    if os.getenv("AGENT_TESTHOOKS_BIN"):
        path = binary("AGENT_TESTHOOKS_BIN", "agent", "rgw-tiering-agent")
    else:
        fallback = ROOT / "build-testhooks" / "agent" / "rgw-tiering-agent"
        path = (
            fallback.resolve()
            if fallback.is_file() and os.access(fallback, os.X_OK)
            else binary("AGENT_TESTHOOKS_BIN", "agent", "rgw-tiering-agent")
        )
    probe = subprocess.run(
        [str(path), "--help"],
        env=dict(os.environ, RGW_TIERING_AGENT_TEST_HOOK="probe:invalid"),
        capture_output=True,
        text=True,
        timeout=10,
    )
    if probe.returncode != 2 or "Error initializing test hook:" not in probe.stderr:
        raise RuntimeError(
            f"{path} was built without TIERING_FAULT_HOOKS=ON "
            "(set AGENT_TESTHOOKS_BIN or build with -DTIERING_FAULT_HOOKS=ON)"
        )
    return path
