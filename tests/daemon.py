# SPDX-License-Identifier: LGPL-2.1-or-later
"""Daemon lifecycle, generated config, structured log inspection, and pause hooks."""

from collections.abc import Callable
from datetime import datetime, timezone
import json
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import tempfile
import time
from typing import Any

from transition_client import TransitionClient


def wait_until(
    predicate: Callable[[], bool],
    *,
    timeout: float = 30.0,
    interval: float = 0.02,
    description: str = "condition",
) -> None:
    """Poll predicate until it returns true or the monotonic deadline expires."""
    deadline = time.monotonic() + timeout
    while True:
        if predicate():
            return
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise TimeoutError(f"timed out after {timeout:.1f}s waiting for {description}")
        time.sleep(min(interval, remaining))


class PauseHook:
    """Controls pause points exposed by rgw-tier-transitiond-testhooks."""

    def __init__(self, pause_dir: Path):
        self.pause_dir = pause_dir
        self._armed: set[str] = set()

    def arm(self, name: str) -> None:
        (self.pause_dir / f"{name}.release").unlink(missing_ok=True)
        (self.pause_dir / f"{name}.reached").unlink(missing_ok=True)
        (self.pause_dir / f"{name}.arm").touch()
        self._armed.add(name)

    def wait_reached(self, name: str, timeout: float = 30.0) -> None:
        reached = self.pause_dir / f"{name}.reached"
        wait_until(reached.exists, timeout=timeout, interval=0.01, description=f"hook {name}")

    def release(self, name: str) -> None:
        (self.pause_dir / f"{name}.release").touch()
        self._armed.discard(name)

    def release_all(self) -> None:
        for name in list(self._armed):
            self.release(name)
        for path in self.pause_dir.glob("*.reached"):
            stem = path.name.removesuffix(".reached")
            (self.pause_dir / f"{stem}.release").touch()


class DaemonHandle:
    """Manages a single transition daemon subprocess and its private runtime directory."""

    def __init__(
        self,
        *,
        binary: Path,
        ceph_conf: Path,
        keyring: Path,
        ceph_identity: str = "client.admin",
        run_dir: Path | None = None,
        pause_hooks: bool = False,
        copy_delay_sec: float | None = None,
        config_overrides: dict[str, Any] | None = None,
    ):
        self._owns_dir = run_dir is None
        self.run_dir = run_dir or Path(tempfile.mkdtemp(prefix="rgw-tier-it-"))
        self.run_dir.mkdir(parents=True, exist_ok=True)
        self.binary = binary
        self.socket_path = self.run_dir / "transition.sock"
        self.lock_path = self.run_dir / "transition.lock"
        self.config_path = self.run_dir / "config.json"
        self.stdout_path = self.run_dir / "stdout.log"
        self.stderr_path = self.run_dir / "stderr.log"
        self.pause_dir = self.run_dir / "pause"
        self.copy_delay_sec = copy_delay_sec
        self.hooks = PauseHook(self.pause_dir) if pause_hooks else None
        self.client = TransitionClient(str(self.socket_path))

        effective_ceph_conf = ceph_conf
        if copy_delay_sec is not None:
            effective_ceph_conf = self.run_dir / "ceph.conf"
            base_conf = ceph_conf.read_text()
            effective_ceph_conf.write_text(
                f"{base_conf}\n[global]\n"
                f"    rgw inject delay sec = {copy_delay_sec}\n"
                f"    rgw inject delay pattern = delay_copy_obj_data_complete\n"
            )

        cfg: dict[str, Any] = {
            "socket_path": str(self.socket_path),
            "socket_mode": "0660",
            "lock_path": str(self.lock_path),
            "worker_threads": 2,
            "accept_queue_capacity": 64,
            "request_read_timeout_ms": 5000,
            "response_write_timeout_ms": 5000,
            "shutdown_grace_ms": 30000,
            "metrics_interval_ms": 1000,
            "allowed_placement_ids": ["default-placement"],
            "allowed_storage_classes": ["STANDARD", "COLD"],
            "ceph_cluster": "ceph",
            "ceph_conf": str(effective_ceph_conf),
            "ceph_identity": ceph_identity,
            "keyring_path": str(keyring),
            "admin_socket_path": "",
            "debug_rgw": "1/5",
            "rgw_realm": "",
            "rgw_zonegroup": "",
            "rgw_zone": "",
            "rados_osd_op_timeout_seconds": 0,
            "rados_mon_op_timeout_seconds": 5,
            "index_lookup": "point",
            "log_discover": False,
        }
        if config_overrides:
            cfg.update(config_overrides)
        self.config = cfg
        self.config_path.write_text(json.dumps(cfg, indent=2))

        env = dict(os.environ)
        lib_dir = binary.parent.parent / "lib"
        if lib_dir.is_dir():
            existing = env.get("LD_LIBRARY_PATH", "")
            env["LD_LIBRARY_PATH"] = f"{lib_dir}:{existing}" if existing else str(lib_dir)
        if self.hooks is not None:
            self.pause_dir.mkdir(parents=True, exist_ok=True)
            env["RGW_TIER_TRANSITIOND_TEST_PAUSE_DIR"] = str(self.pause_dir)
        self._env = env

        self.proc: subprocess.Popen[bytes] | None = None
        self._stdout_file = None
        self._stderr_file = None

    def start(self, timeout: float = 30.0) -> None:
        self._stdout_file = self.stdout_path.open("wb")
        self._stderr_file = self.stderr_path.open("wb")
        self.proc = subprocess.Popen(
            [str(self.binary), "--config", str(self.config_path)],
            stdout=self._stdout_file,
            stderr=self._stderr_file,
            env=self._env,
        )

        def is_ready() -> bool:
            assert self.proc is not None
            if self.proc.poll() is not None:
                raise RuntimeError(
                    f"daemon exited early with rc={self.proc.returncode}: {self.stderr_text()}"
                )
            return any(ev.get("event") == "ready" for ev in self.events())

        wait_until(is_ready, timeout=timeout, description="daemon ready event")

    def restart(self, timeout: float = 30.0) -> None:
        """Restart the daemon with the same config, socket path, and lock path."""
        self.stop(timeout=timeout)
        self.start(timeout=timeout)

    def _copy_delay_lines(self) -> list[str]:
        return [line for line in self.stderr_text().splitlines() if "injecting delay of" in line]

    def copy_delay_count(self) -> int:
        return len(self._copy_delay_lines())

    def wait_copy_delay(self, *, after_count: int = 0, timeout: float = 30.0) -> float:
        """Wait for the next injected copy delay log line and return its monotonic deadline."""
        if self.copy_delay_sec is None:
            raise RuntimeError("daemon was not started with copy_delay_sec")
        captured: list[str] = []

        def seen() -> bool:
            lines = self._copy_delay_lines()
            if len(lines) > after_count:
                captured.append(lines[after_count])
                return True
            return False

        wait_until(seen, timeout=timeout, interval=0.01, description="injected copy delay log line")
        seen_mono = time.monotonic()
        match = re.match(
            r"^(\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}(?:\.\d+)?)([+-]\d{4}|Z)",
            captured[0],
        )
        if not match:
            raise RuntimeError(
                f"could not parse timestamp from copy delay log line: {captured[0]!r}"
            )
        ts_part, tz_part = match.groups()
        tz_norm = "+00:00" if tz_part == "Z" else f"{tz_part[:3]}:{tz_part[3:]}"
        line_dt = datetime.fromisoformat(f"{ts_part}{tz_norm}").astimezone(timezone.utc)
        elapsed = max(0.0, (datetime.now(timezone.utc) - line_dt).total_seconds())
        remaining = self.copy_delay_sec - elapsed
        if remaining <= 0:
            raise AssertionError(
                f"injected copy delay already expired before action ({-remaining:.3f}s late)"
            )
        return seen_mono + remaining

    @staticmethod
    def assert_before_deadline(deadline: float, label: str = "action") -> None:
        remaining = deadline - time.monotonic()
        assert remaining > 0, (
            f"{label} finished after injected copy delay elapsed ({-remaining:.3f}s late)"
        )

    def events(self) -> list[dict[str, Any]]:
        if not self.stdout_path.exists():
            return []
        out: list[dict[str, Any]] = []
        for line in self.stdout_path.read_text(errors="replace").splitlines():
            line = line.strip()
            if not line:
                continue
            try:
                out.append(json.loads(line))
            except json.JSONDecodeError:
                continue
        return out

    def transition_event(self, job_id: str, timeout: float = 5.0) -> dict[str, Any]:
        found: list[dict[str, Any]] = []

        def check() -> bool:
            for ev in self.events():
                if ev.get("event") == "transition" and ev.get("job_id") == job_id:
                    found.append(ev)
                    return True
            return False

        wait_until(check, timeout=timeout, description=f"transition log for {job_id}")
        return found[0]

    def metrics_events(self) -> list[dict[str, Any]]:
        return [ev for ev in self.events() if ev.get("event") == "metrics"]

    def stderr_text(self) -> str:
        if not self.stderr_path.exists():
            return ""
        return self.stderr_path.read_text(errors="replace")

    def send_signal(self, sig: int = signal.SIGTERM) -> None:
        if self.proc is not None and self.proc.poll() is None:
            self.proc.send_signal(sig)

    def wait_event(self, event_name: str, timeout: float = 30.0) -> dict[str, Any]:
        found: list[dict[str, Any]] = []

        def check() -> bool:
            for ev in self.events():
                if ev.get("event") == event_name:
                    found.append(ev)
                    return True
            return False

        wait_until(check, timeout=timeout, description=f"daemon event {event_name}")
        return found[0]

    def stop(
        self,
        *,
        sig: int = signal.SIGTERM,
        timeout: float = 40.0,
        release_hooks: bool = True,
    ) -> int | None:
        if release_hooks and self.hooks is not None:
            self.hooks.release_all()
        if self.proc is None:
            return None
        if self.proc.poll() is None:
            self.proc.send_signal(sig)
            try:
                self.proc.wait(timeout=timeout)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait(timeout=10)
        rc = self.proc.returncode
        self._close_logs()
        return rc

    def _close_logs(self) -> None:
        if self._stdout_file is not None:
            self._stdout_file.close()
            self._stdout_file = None
        if self._stderr_file is not None:
            self._stderr_file.close()
            self._stderr_file = None

    def cleanup(self) -> None:
        try:
            self.stop(timeout=20.0, release_hooks=True)
        finally:
            self._close_logs()
            if self._owns_dir and self.run_dir.exists():
                shutil.rmtree(self.run_dir, ignore_errors=True)
