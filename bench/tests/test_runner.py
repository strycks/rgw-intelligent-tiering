# SPDX-License-Identifier: LGPL-2.1-or-later
"""Tests for runner transcripts, redaction, SSH quoting, Ctrl-C cleanup, and manifest updates."""

from __future__ import annotations

import io
import json
import sys
from collections.abc import Sequence
from datetime import UTC, datetime
from pathlib import Path
from typing import BinaryIO

import pytest

from rgw_tiering_bench.cli import run_cli
from rgw_tiering_bench.config import EXIT_OK, EXIT_USAGE, SSHConfig
from rgw_tiering_bench.io_util import atomic_write_json, update_manifest
from rgw_tiering_bench.phases import read_all
from rgw_tiering_bench.runner import (
    CommandError,
    Runner,
    RunOpts,
    redact_argv,
    ssh_argv,
)

FIXTURES_DIR = Path(__file__).parent / "fixtures"


class _FakeClock:
    def __init__(self) -> None:
        self._sec = 0

    def __call__(self) -> datetime:
        self._sec += 1
        return datetime(2026, 10, 8, 12, 0, self._sec, tzinfo=UTC)


class _FakeProcess:
    def __init__(
        self,
        exit_code: int = 0,
        stdout: bytes = b"",
        stderr: bytes = b"",
        *,
        timed_out: bool = False,
        raise_interrupt: bool = False,
    ) -> None:
        self._exit_code = exit_code
        self._stdout = stdout
        self._stderr = stderr
        self._timed_out = timed_out
        self._raise_interrupt = raise_interrupt
        self.terminated = False

    def wait_with_timeout(self, timeout_s: float | None) -> tuple[int, bytes, bytes, bool]:
        _ = timeout_s
        if self._raise_interrupt:
            raise KeyboardInterrupt
        return self._exit_code, self._stdout, self._stderr, self._timed_out

    def terminate_group(self, *, grace_s: float, sleep: object) -> int:
        _ = grace_s, sleep
        self.terminated = True
        return -15


def test_runner_transcript_and_sequences(tmp_path: Path) -> None:
    r1 = Runner(tmp_path, clock=_FakeClock())

    res = r1.run("cmd", [sys.executable, "-c", "print('hello-world')"])
    assert res.exit_code == 0
    t1 = json.loads((tmp_path / "commands" / "0001-cmd.json").read_text(encoding="utf-8"))
    assert t1["seq"] == 1
    assert t1["exit_code"] == 0
    assert "hello-world" in t1["stdout"]

    with pytest.raises(CommandError, match="exited with code 42"):
        r1.run(
            "cmd",
            [sys.executable, "-c", "import sys; sys.stderr.write('failed msg'); sys.exit(42)"],
        )
    t2 = json.loads((tmp_path / "commands" / "0002-cmd.json").read_text(encoding="utf-8"))
    assert t2["seq"] == 2
    assert t2["exit_code"] == 42

    large_script = "import sys; sys.stdout.write('A' * 1050000)"
    r1.run("cmd", [sys.executable, "-c", large_script])
    t3 = json.loads((tmp_path / "commands" / "0003-cmd.json").read_text(encoding="utf-8"))
    assert "stdout" not in t3
    assert t3["stdout_file"] == "0003-cmd.out"
    assert len((tmp_path / "commands" / "0003-cmd.out").read_bytes()) == 1050000

    # A second Runner on the same directory continues sequencing without overwriting.
    r2 = Runner(tmp_path, clock=_FakeClock())
    r2.run("cmd", [sys.executable, "-c", "print('fourth')"])
    r2.run("cmd", [sys.executable, "-c", "print('fifth')"])

    json_files = sorted(p.name for p in (tmp_path / "commands").glob("*.json"))
    assert json_files == [f"{i:04d}-cmd.json" for i in range(1, 6)]


def test_runner_redacts_secrets_in_argv_output_and_errors(tmp_path: Path) -> None:
    secret_val = "s3cr3t-value-xyz"
    argv = [
        "tool",
        "AWS_SECRET_ACCESS_KEY=inline-secret",
        "--secret-key=eq-secret",
        "--access-key",
        "AKIAFAKE000000000000",
        f"--note={secret_val}",
    ]
    redacted = redact_argv(argv, extra_secrets=[secret_val])
    assert "inline-secret" not in " ".join(redacted)
    assert "eq-secret" not in " ".join(redacted)
    assert "AKIAFAKE000000000000" not in " ".join(redacted)
    assert secret_val not in " ".join(redacted)

    def starter(
        a: Sequence[str],
        env: dict[str, str] | None,
        cwd: str | None,
        out: BinaryIO | None,
        err: BinaryIO | None,
    ) -> _FakeProcess:
        _ = a, env, cwd, out, err
        return _FakeProcess(
            exit_code=1,
            stdout=f"ok {secret_val}\n".encode(),
            stderr=f"boom {secret_val}\n".encode(),
        )

    runner = Runner(tmp_path, clock=_FakeClock(), process_starter=starter)
    with pytest.raises(CommandError) as exc_info:
        runner.run(
            "secret_cmd",
            argv,
            RunOpts(env=[f"WARP_SECRET_KEY={secret_val}"]),
        )
    assert secret_val not in str(exc_info.value)
    transcript = (tmp_path / "commands" / "0001-secret_cmd.json").read_text(encoding="utf-8")
    assert secret_val not in transcript
    assert "inline-secret" not in transcript
    assert "AKIAFAKE000000000000" not in transcript
    # Field set matches Go's transcript fixture.
    go_transcript = json.loads((FIXTURES_DIR / "go_transcript.json").read_text(encoding="utf-8"))
    cur_transcript = json.loads(transcript)
    assert set(cur_transcript.keys()) == set(go_transcript.keys())


def test_runner_interrupt_terminates_group_and_writes_transcript(tmp_path: Path) -> None:
    proc = _FakeProcess(raise_interrupt=True)
    sleeps: list[float] = []

    def starter(
        a: Sequence[str],
        env: dict[str, str] | None,
        cwd: str | None,
        out: BinaryIO | None,
        err: BinaryIO | None,
    ) -> _FakeProcess:
        _ = a, env, cwd, out, err
        return proc

    runner = Runner(tmp_path, clock=_FakeClock(), sleep=sleeps.append, process_starter=starter)
    with pytest.raises(KeyboardInterrupt):
        runner.run("long_cmd", ["fake"])
    assert proc.terminated
    t = json.loads((tmp_path / "commands" / "0001-long_cmd.json").read_text(encoding="utf-8"))
    assert t["exit_code"] == -1


def test_runner_timeout_and_allow_exit_codes(tmp_path: Path) -> None:
    def starter(
        a: Sequence[str],
        env: dict[str, str] | None,
        cwd: str | None,
        out: BinaryIO | None,
        err: BinaryIO | None,
    ) -> _FakeProcess:
        _ = a, env, cwd, out, err
        return _FakeProcess(exit_code=-1, stderr=b"timed out", timed_out=True)

    runner = Runner(tmp_path, clock=_FakeClock(), process_starter=starter)
    res = runner.run("timeout_cmd", ["fake"], RunOpts(timeout_s=0.5, allow_exit_codes=[-1]))
    assert res.timed_out
    assert res.exit_code == -1


def test_ssh_argv_single_quotes_remote_command() -> None:
    ssh = SSHConfig(user="ops", options=["-o", "BatchMode=yes"])
    cmd = ssh_argv(ssh, "node-1", ["echo", "a b", "it's", "$(id)"])
    assert cmd == [
        "ssh",
        "-o",
        "BatchMode=yes",
        "ops@node-1",
        "echo 'a b' 'it'\"'\"'s' '$(id)'",
    ]


def test_update_manifest_is_atomic(tmp_path: Path) -> None:
    atomic_write_json(tmp_path / "manifest.json", {"run_id": "R1", "system": "agent"})
    updated = update_manifest(tmp_path, {"day_seconds": 60})
    assert updated == {"run_id": "R1", "system": "agent", "day_seconds": 60}
    reloaded = json.loads((tmp_path / "manifest.json").read_text(encoding="utf-8"))
    assert reloaded == updated
    assert not list(tmp_path.glob("*.tmp-*"))


def test_cli_mark_command(tmp_path: Path) -> None:
    cfg_path = tmp_path / "bench.json"
    cfg_path.write_text(
        json.dumps(
            {
                "system": "agent",
                "evidence_root": str(tmp_path / "ev"),
                "s3_endpoints": ["http://localhost:8080"],
                "s3_region": "default",
                "bucket": "bench-it",
                "target_storage_class": "COLD",
                "storage_classes": ["STANDARD", "COLD"],
                "warp_cmd": ["warp"],
                "warp_version": "v1.6.1",
                "object_size": "4KiB",
                "object_count": 10,
                "put_concurrent": 1,
                "put_tail_duration": "1s",
                "get_duration": "1s",
                "get_concurrent": 1,
                "list_interval_s": 1,
                "settle_timeout_s": 10,
                "stall_window_s": 10,
                "resettle_timeout_s": 10,
                "max_container_age_s": 10,
                "ceph_cmd": [],
                "docker_cmd": ["docker"],
                "ssh": {"user": "root", "options": []},
                "hosts": [
                    {
                        "name": "h1",
                        "address": "h1",
                        "components": ["agent", "transitiond", "ingress"],
                    }
                ],
                "agent_config_in_container": "/etc/agent.json",
                "prometheus_step_s": 15,
                "provenance_file": "/root/provenance.json",
            }
        ),
        encoding="utf-8",
    )
    err = io.StringIO()
    assert run_cli(["mark", "--config", str(cfg_path), "--run", "R1"], stderr=err) == EXIT_USAGE
    assert (
        run_cli(
            ["mark", "--config", str(cfg_path), "--run", "R1", "--name", "manual event"],
            stderr=io.StringIO(),
        )
        == EXIT_OK
    )
    recs = read_all(tmp_path / "ev" / "R1" / "phases.jsonl")
    assert len(recs) == 1
    assert recs[0].phase == "mark"
    assert recs[0].name == "manual event"


def test_runner_kills_term_ignoring_grandchild_after_leader_exits(tmp_path: Path) -> None:
    import os
    import time

    pid_file = tmp_path / "child.pid"
    script = (
        "import os, signal, subprocess, sys, time; "
        "c = subprocess.Popen([sys.executable, '-c', "
        "'import signal, time; signal.signal(signal.SIGTERM, signal.SIG_IGN); time.sleep(10)']); "
        f"open({str(pid_file)!r}, 'w').write(str(c.pid)); "
        "time.sleep(0.05); "
        "sys.exit(0)"
    )
    # Wait: make parent exit cleanly after spawning child so leader is already gone
    # when wait finishes or timeout triggers. Here we use a script where parent waits
    # briefly and exits on SIGTERM while grandchild ignores SIGTERM.
    script2 = (
        "import signal, subprocess, sys, time; "
        "c = subprocess.Popen([sys.executable, '-c', "
        "'import signal, time; signal.signal(signal.SIGTERM, signal.SIG_IGN); time.sleep(10)']); "
        f"open({str(pid_file)!r}, 'w').write(str(c.pid)); "
        "time.sleep(10)"
    )
    _ = script
    runner = Runner(tmp_path, clock=_FakeClock())
    res = runner.run(
        "grandchild",
        [sys.executable, "-c", script2],
        RunOpts(timeout_s=0.35, allow_exit_codes=[-1]),
    )
    assert res.timed_out
    assert res.exit_code == -1
    child_pid = int(pid_file.read_text(encoding="utf-8").strip())
    # Give kernel a moment to reap/remove process entry.
    deadline = time.monotonic() + 2.0
    alive = True
    while time.monotonic() < deadline:
        try:
            os.kill(child_pid, 0)
        except ProcessLookupError:
            alive = False
            break
        time.sleep(0.05)
    if alive:
        os.kill(child_pid, 9)
    assert not alive, f"grandchild {child_pid} survived timeout cleanup"


def test_runner_copy_failure_returns_minus_one_without_traceback(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    if not Path("/dev/full").exists():
        pytest.skip("/dev/full not available")
    runner = Runner(tmp_path, clock=_FakeClock())
    with Path("/dev/full").open("wb", buffering=0) as full_fh:
        res = runner.run(
            "copy_fail",
            [sys.executable, "-c", "print('abc')"],
            RunOpts(capture_stdout=full_fh, allow_exit_codes=[-1]),
        )
    captured = capsys.readouterr()
    assert "Traceback" not in captured.err
    assert res.exit_code == -1


def test_runner_timeout_nonpositive_signal_and_allow_start_error(tmp_path: Path) -> None:
    runner = Runner(tmp_path, clock=_FakeClock())
    # timeout_s=0 must not time out.
    res = runner.run(
        "zero_timeout",
        [sys.executable, "-c", "import time; time.sleep(0.05); print('ok')"],
        RunOpts(timeout_s=0),
    )
    assert res.exit_code == 0
    assert not res.timed_out

    # Terminated by signal records -1 (not -15).
    res_sig = runner.run(
        "self_term",
        [sys.executable, "-c", "import os, signal; os.kill(os.getpid(), signal.SIGTERM)"],
        RunOpts(allow_exit_codes=[-1]),
    )
    assert res_sig.exit_code == -1
    t_sig = json.loads((tmp_path / res_sig.transcript_file).read_text(encoding="utf-8"))
    assert t_sig["exit_code"] == -1

    # Missing executable with allow_exit_codes=[-1] succeeds with exit_code -1.
    res_missing = runner.run(
        "missing_exec",
        ["/nonexistent/rgw-bench-binary-xyz"],
        RunOpts(allow_exit_codes=[-1]),
    )
    assert res_missing.exit_code == -1


def test_runner_redacts_json_secrets_escaped_slashes_and_large_out(tmp_path: Path) -> None:
    raw_secret = "abc/def/ghi"
    escaped_secret = raw_secret.replace("/", r"\/")
    json_payload = (
        '{"access_key": "AKIA_JSON_123", "secret_key":"JSON_SEC_456",'
        f' "note": "{escaped_secret}"}}'
    )
    script = f"import sys; sys.stdout.write({json_payload!r} + '\\n' + 'X' * (1024 * 1024 + 100))"
    runner = Runner(tmp_path, clock=_FakeClock())
    res = runner.run(
        "big_secret",
        [sys.executable, "-c", script],
        RunOpts(env=[f"MY_SECRET={raw_secret}"]),
    )
    t = json.loads((tmp_path / res.transcript_file).read_text(encoding="utf-8"))
    out_file = tmp_path / "commands" / t["stdout_file"]
    content = out_file.read_text(encoding="utf-8")
    assert "AKIA_JSON_123" not in content
    assert "JSON_SEC_456" not in content
    assert escaped_secret not in content
    assert raw_secret not in content
    assert "[REDACTED]" in content


def test_update_manifest_requires_existing_sorts_keys_no_lf(tmp_path: Path) -> None:
    with pytest.raises(FileNotFoundError):
        update_manifest(tmp_path, {"a": 1})
    assert not (tmp_path / "manifest.json").exists()

    (tmp_path / "manifest.json").write_text('{"z": 1}', encoding="utf-8")
    update_manifest(tmp_path, {"a": 2})
    raw = (tmp_path / "manifest.json").read_text(encoding="utf-8")
    assert raw == '{\n  "a": 2,\n  "z": 1\n}'
    assert not raw.endswith("\n")


def test_runner_handles_short_writes_and_stop_event(tmp_path: Path) -> None:
    import threading
    from typing import cast

    class _ShortWriteStream:
        def __init__(self) -> None:
            self.buf = bytearray()

        def write(self, data: bytes | memoryview) -> int:
            view = bytes(data)
            chunk = view[:2]
            self.buf.extend(chunk)
            return len(chunk)

    stream = _ShortWriteStream()
    runner = Runner(tmp_path, clock=_FakeClock())
    res = runner.run(
        "short_write",
        [sys.executable, "-c", "print('abcdefghi')"],
        RunOpts(capture_stdout=cast(BinaryIO, stream)),
    )
    assert res.exit_code == 0
    assert bytes(stream.buf) == b"abcdefghi\n"

    stop = threading.Event()
    timer = threading.Timer(0.15, stop.set)
    timer.start()
    try:
        with pytest.raises(KeyboardInterrupt):
            runner.run(
                "stopped",
                [sys.executable, "-c", "import time; time.sleep(10)"],
                RunOpts(stop_event=stop),
            )
    finally:
        timer.cancel()
    t = json.loads((tmp_path / "commands" / "0002-stopped.json").read_text(encoding="utf-8"))
    assert t["exit_code"] == -1


@pytest.mark.parametrize("leader_exit", [0, 3])
def test_runner_kills_group_when_child_holds_pipe_after_leader_exits(
    tmp_path: Path, leader_exit: int
) -> None:
    import os
    import time

    pid_file = tmp_path / f"holder_{leader_exit}.pid"
    cmd = (
        f'{sys.executable} -c "import signal, time; '
        "signal.signal(signal.SIGTERM, signal.SIG_IGN); "
        f'time.sleep(333)" & echo $! > {pid_file!s}; sleep 0.3; exit {leader_exit}'
    )
    runner = Runner(tmp_path, clock=_FakeClock())
    res = runner.run(
        f"pipe_holder_{leader_exit}",
        ["bash", "-c", cmd],
        RunOpts(allow_exit_codes=[-1, 3]),
    )
    assert res.exit_code == -1
    assert b"output mirror timed out" in res.stderr

    child_pid = int(pid_file.read_text(encoding="utf-8").strip())
    deadline = time.monotonic() + 2.0
    alive = True
    while time.monotonic() < deadline:
        try:
            os.kill(child_pid, 0)
        except ProcessLookupError:
            alive = False
            break
        time.sleep(0.05)
    if alive:
        os.kill(child_pid, 9)
    assert not alive, f"pipe-holding child {child_pid} survived exit {leader_exit}"


def test_runner_redacts_escaped_json_secret_and_access_key(tmp_path: Path) -> None:
    raw_secret = "ZZTOP/SEC/VAL"
    escaped_nested = r"{\"access_key\" : \"AKIA_ESC_999\", \"secret_key\":\"ZZTOP\/SEC\/VAL\"}"
    helper = tmp_path / "emit.py"
    helper.write_text(f"print({escaped_nested!r})\n", encoding="utf-8")
    runner = Runner(tmp_path, clock=_FakeClock())
    res = runner.run(
        "nested_json",
        [sys.executable, str(helper)],
        RunOpts(env=[f"MY_SECRET={raw_secret}"]),
    )
    transcript = (tmp_path / res.transcript_file).read_text(encoding="utf-8")
    assert "AKIA_ESC_999" not in transcript
    assert "ZZTOP" not in transcript
    assert "[REDACTED]" in transcript
    # Also test escaped JSON directly in argv.
    res2 = runner.run(
        "nested_json_argv",
        [sys.executable, "-c", "pass", escaped_nested],
        RunOpts(env=[f"MY_SECRET={raw_secret}"]),
    )
    transcript2 = (tmp_path / res2.transcript_file).read_text(encoding="utf-8")
    assert "AKIA_ESC_999" not in transcript2
    assert "ZZTOP" not in transcript2
    assert "[REDACTED]" in transcript2


def test_runner_kills_group_when_thread_start_fails(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    import os
    import subprocess
    import threading
    import time

    spawned: list[int] = []
    real_popen = subprocess.Popen
    real_start = threading.Thread.start
    calls = {"n": 0}

    def _tracking_popen(*args: object, **kwargs: object) -> subprocess.Popen[bytes]:
        p: subprocess.Popen[bytes] = real_popen(*args, **kwargs)  # type: ignore[call-overload]
        spawned.append(p.pid)
        return p

    def _fail_second_start(self: threading.Thread) -> None:
        calls["n"] += 1
        if calls["n"] == 2:
            raise RuntimeError("injected thread start failure")
        real_start(self)

    monkeypatch.setattr(subprocess, "Popen", _tracking_popen)
    monkeypatch.setattr(threading.Thread, "start", _fail_second_start)
    runner = Runner(tmp_path, clock=_FakeClock())
    with pytest.raises(RuntimeError, match="thread start failure"):
        runner.run("thread_fail", ["sleep", "30"])

    assert len(spawned) == 1
    pid = spawned[0]
    deadline = time.monotonic() + 2.0
    alive = True
    while time.monotonic() < deadline:
        try:
            os.kill(pid, 0)
        except ProcessLookupError:
            alive = False
            break
        time.sleep(0.05)
    if alive:
        os.kill(pid, 9)
    assert not alive, f"process {pid} survived thread start failure"


def test_runner_checks_stop_event_after_wait_and_join(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    import threading

    from rgw_tiering_bench.runner import _SubprocessHandle

    stop = threading.Event()
    real_join = _SubprocessHandle._join_pipes

    def _set_stop_during_join(self: _SubprocessHandle) -> tuple[bytes, bytes, bool]:
        stop.set()
        return real_join(self)

    monkeypatch.setattr(_SubprocessHandle, "_join_pipes", _set_stop_during_join)
    runner = Runner(tmp_path, clock=_FakeClock())
    with pytest.raises(KeyboardInterrupt):
        runner.run("late_stop", [sys.executable, "-c", "print('ok')"], RunOpts(stop_event=stop))

    # Stop set during successful wait() must skip _join_pipes inside wait_with_timeout.
    stop2 = threading.Event()
    join_called = {"n": 0}
    real_wait = __import__("subprocess").Popen.wait

    def _wait_and_stop(self: object, timeout: float | None = None) -> int:
        rc: int = real_wait(self, timeout=timeout)
        stop2.set()
        return rc

    def _spy_join(self: _SubprocessHandle) -> tuple[bytes, bytes, bool]:
        join_called["n"] += 1
        return real_join(self)

    monkeypatch.setattr(__import__("subprocess").Popen, "wait", _wait_and_stop)
    monkeypatch.setattr(_SubprocessHandle, "_join_pipes", _spy_join)
    handle = _SubprocessHandle(
        [sys.executable, "-c", "print('ok')"],
        env=None,
        cwd=None,
        capture_stdout=None,
        capture_stderr=None,
    )
    with pytest.raises(KeyboardInterrupt):
        handle.wait_with_timeout(None, stop_event=stop2)
    assert join_called["n"] == 0


def test_runner_kills_group_on_exit_3_with_redirected_streams(tmp_path: Path) -> None:
    import os
    import time

    pid_file = tmp_path / "redir_child.pid"
    cmd = (
        f'{sys.executable} -c "import signal, time; '
        "signal.signal(signal.SIGTERM, signal.SIG_IGN); "
        f'time.sleep(333)" </dev/null >/dev/null 2>&1 & '
        f"echo $! > {pid_file!s}; sleep 0.2; exit 3"
    )
    runner = Runner(tmp_path, clock=_FakeClock())
    res = runner.run("exit3_redir", ["bash", "-c", cmd], RunOpts(allow_exit_codes=[3]))
    assert res.exit_code == 3

    child_pid = int(pid_file.read_text(encoding="utf-8").strip())
    deadline = time.monotonic() + 2.0
    alive = True
    while time.monotonic() < deadline:
        try:
            os.kill(child_pid, 0)
        except ProcessLookupError:
            alive = False
            break
        time.sleep(0.05)
    if alive:
        os.kill(child_pid, 9)
    assert not alive, f"child {child_pid} with redirected streams survived exit 3"
