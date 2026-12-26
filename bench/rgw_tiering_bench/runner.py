# SPDX-License-Identifier: LGPL-2.1-or-later
"""Subprocess command runner with transcript logging, redaction, and SSH quoting."""

from __future__ import annotations

import contextlib
import errno
import json
import os
import re
import shlex
import signal
import subprocess
import threading
import time
from collections.abc import Callable, Sequence
from dataclasses import dataclass, field
from datetime import UTC, datetime
from pathlib import Path
from typing import BinaryIO, Protocol

from .config import SSHConfig
from .io_util import format_rfc3339_utc

MAX_INLINE_STDOUT_BYTES = 1024 * 1024  # 1 MiB
_SENSITIVE_VALUE_FLAGS = {"--secret-key", "--access-key"}

_SECRET_PATTERNS: list[re.Pattern[str]] = [
    re.compile(r"(?i)(aws_secret_access_key|warp_secret_key)=([^\s]+)"),
    re.compile(r"(?i)(secret_key|secret)=([^\s]+)"),
    re.compile(r"(?i)(--secret-key)(=|\s+)([^\s]+)"),
    re.compile(r"(?i)(--access-key)(=|\s+)([^\s]+)"),
    re.compile(r'(?i)("(?:secret_key|access_key)"\s*:\s*)"((?:\\.|[^"\\])*)"'),
    re.compile(r'(?i)(\\"(?:secret_key|access_key)\\"\s*:\s*)\\"((?:\\\\.|\\(?!")|[^"\\])*)\\"'),
]

Clock = Callable[[], datetime]
SleepFn = Callable[[float], None]


def _utc_now() -> datetime:
    return datetime.now(UTC)


def redact_text(text: str, *, extra_secrets: Sequence[str] = ()) -> str:
    """Replace sensitive credential values in free-form text with [REDACTED]."""
    out = text
    for secret in extra_secrets:
        if not secret:
            continue
        double_escaped = secret.replace("/", r"\\/")
        if double_escaped != secret:
            out = out.replace(double_escaped, "[REDACTED]")
        escaped = secret.replace("/", r"\/")
        if escaped != secret:
            out = out.replace(escaped, "[REDACTED]")
        out = out.replace(secret, "[REDACTED]")
    out = _SECRET_PATTERNS[0].sub(r"\1=[REDACTED]", out)
    out = _SECRET_PATTERNS[1].sub(r"\1=[REDACTED]", out)
    out = _SECRET_PATTERNS[2].sub(r"\1\2[REDACTED]", out)
    out = _SECRET_PATTERNS[3].sub(r"\1\2[REDACTED]", out)
    out = _SECRET_PATTERNS[4].sub(r'\1"[REDACTED]"', out)
    out = _SECRET_PATTERNS[5].sub(r'\1\\"[REDACTED]\\"', out)
    return out


def redact_argv(argv: Sequence[str], *, extra_secrets: Sequence[str] = ()) -> list[str]:
    """Replace sensitive credential values in argv (including split flag values)."""
    redacted: list[str] = []
    redact_next = False
    for arg in argv:
        if redact_next:
            redacted.append("[REDACTED]")
            redact_next = False
            continue
        if arg.lower() in _SENSITIVE_VALUE_FLAGS:
            redacted.append(arg)
            redact_next = True
            continue
        redacted.append(redact_text(arg, extra_secrets=extra_secrets))
    return redacted


def ssh_argv(
    ssh: SSHConfig,
    address: str,
    remote_argv: Sequence[str],
    *,
    ssh_bin: str = "ssh",
) -> list[str]:
    """Build an ssh argument list executing remote_argv quoted exactly once."""
    if not remote_argv:
        raise ValueError("empty remote command argv")
    remote_cmd = " ".join(shlex.quote(arg) for arg in remote_argv)
    return [ssh_bin, *ssh.options, f"{ssh.user}@{address}", remote_cmd]


def _extract_env_secrets(env: Sequence[str] | dict[str, str] | None) -> list[str]:
    secrets: list[str] = []
    items: list[tuple[str, str]] = []
    if isinstance(env, dict):
        items = list(env.items())
    elif env is not None:
        for entry in env:
            if "=" in entry:
                k, v = entry.split("=", 1)
                items.append((k, v))
    for k, v in items:
        if not v:
            continue
        upper = k.upper()
        if "SECRET" in upper or "PASSWORD" in upper or "KEYRING" in upper or "ACCESS_KEY" in upper:
            secrets.append(v)
    return secrets


class ProcessHandle(Protocol):
    """Minimal process handle interface for deterministic runner testing."""

    def wait_with_timeout(self, timeout_s: float | None) -> tuple[int, bytes, bytes, bool]:
        """Wait for exit and return (exit_code, stdout, stderr, timed_out)."""

    def terminate_group(self, *, grace_s: float, sleep: SleepFn) -> int:
        """Stop the process group and return the exit code."""


def _write_all(stream: BinaryIO, data: bytes) -> None:
    view = memoryview(data)
    written = 0
    while written < len(view):
        n = stream.write(view[written:])
        if n is None:
            raise OSError("mirror write returned None")
        if n <= 0:
            raise OSError("short write to mirror stream")
        written += n


def _normalize_exit_code(code: int) -> int:
    # Match Go: signals and process failures report -1 rather than negative signal numbers.
    return -1 if code < 0 else code


class _SubprocessHandle:
    def __init__(
        self,
        argv: Sequence[str],
        *,
        env: dict[str, str] | None,
        cwd: str | None,
        capture_stdout: BinaryIO | None,
        capture_stderr: BinaryIO | None,
    ) -> None:
        self._proc = subprocess.Popen(
            list(argv),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            env=env,
            cwd=cwd,
            shell=False,
            start_new_session=True,
        )
        self._io_lock = threading.Lock()
        self._stdout_chunks: list[bytes] = []
        self._stderr_chunks: list[bytes] = []
        self._io_errors: list[str] = []
        self._t_out = threading.Thread(
            target=self._drain,
            args=(
                self._proc.stdout,
                self._stdout_chunks,
                capture_stdout,
                self._io_lock,
                self._io_errors,
            ),
            daemon=True,
        )
        self._t_err = threading.Thread(
            target=self._drain,
            args=(
                self._proc.stderr,
                self._stderr_chunks,
                capture_stderr,
                self._io_lock,
                self._io_errors,
            ),
            daemon=True,
        )
        try:
            self._t_out.start()
            self._t_err.start()
        except BaseException:
            # Kill and reap the newly spawned process group so no orphan survives.
            self._signal_group(signal.SIGKILL)
            self._proc.wait()
            if self._proc.stdout is not None and not self._t_out.is_alive():
                self._proc.stdout.close()
            if self._proc.stderr is not None and not self._t_err.is_alive():
                self._proc.stderr.close()
            if self._t_out.is_alive():
                self._t_out.join(timeout=2.0)
            if self._t_err.is_alive():
                self._t_err.join(timeout=2.0)
            raise

    @staticmethod
    def _drain(
        pipe: BinaryIO | None,
        chunks: list[bytes],
        mirror: BinaryIO | None,
        lock: threading.Lock,
        io_errors: list[str],
    ) -> None:
        if pipe is None:
            return
        try:
            while True:
                data = pipe.read(65536)
                if not data:
                    break
                with lock:
                    chunks.append(data)
                if mirror is not None:
                    _write_all(mirror, data)
        except BaseException as exc:
            with lock:
                io_errors.append(str(exc))
        finally:
            pipe.close()

    def _has_io_errors(self) -> bool:
        with self._io_lock:
            return bool(self._io_errors)

    def _take_io_error_bytes(self) -> bytes:
        with self._io_lock:
            if not self._io_errors:
                return b""
            return ("; ".join(self._io_errors) + "\n").encode("utf-8", errors="replace")

    def _join_pipes(self) -> tuple[bytes, bytes, bool]:
        self._t_out.join(timeout=2.0)
        self._t_err.join(timeout=2.0)
        timed_out = False
        if self._t_out.is_alive() or self._t_err.is_alive():
            timed_out = True
            with self._io_lock:
                self._io_errors.append("output mirror timed out")
            # Kill the whole group so pipe-holding descendants release the pipes.
            self._signal_group(signal.SIGKILL)
            self._proc.wait()
            self._t_out.join(timeout=2.0)
            self._t_err.join(timeout=2.0)
        with self._io_lock:
            out = b"".join(self._stdout_chunks)
            err = b"".join(self._stderr_chunks)
        return out, err, timed_out

    def _signal_group(self, sig: int) -> None:
        with contextlib.suppress(ProcessLookupError):
            os.killpg(self._proc.pid, sig)

    def terminate_group(self, *, grace_s: float, sleep: SleepFn) -> int:
        # Always signal the whole process group, even if the leader has already exited,
        # so grandchildren ignoring SIGTERM cannot survive cleanup.
        self._signal_group(signal.SIGTERM)
        if grace_s > 0:
            deadline = time.monotonic() + grace_s
            while time.monotonic() < deadline:
                try:
                    os.killpg(self._proc.pid, 0)
                except ProcessLookupError:
                    break
                remaining = deadline - time.monotonic()
                if remaining > 0:
                    sleep(min(0.02, remaining))
        self._signal_group(signal.SIGKILL)
        return _normalize_exit_code(self._proc.wait())

    def wait_with_timeout(
        self,
        timeout_s: float | None,
        *,
        stop_event: threading.Event | None = None,
    ) -> tuple[int, bytes, bytes, bool]:
        effective_timeout = timeout_s if (timeout_s is not None and timeout_s > 0) else None
        deadline = (time.monotonic() + effective_timeout) if effective_timeout is not None else None
        timed_out = False
        interrupted = False
        copy_failed = False

        while True:
            if stop_event is not None and stop_event.is_set():
                interrupted = True
                self.terminate_group(grace_s=0.1, sleep=time.sleep)
                break
            if self._has_io_errors():
                copy_failed = True
                self.terminate_group(grace_s=0.1, sleep=time.sleep)
                break
            poll_wait = 0.05
            if deadline is not None:
                rem = deadline - time.monotonic()
                if rem <= 0:
                    timed_out = True
                    self.terminate_group(grace_s=0.1, sleep=time.sleep)
                    break
                poll_wait = min(poll_wait, rem)
            try:
                exit_code = self._proc.wait(timeout=poll_wait)
                break
            except subprocess.TimeoutExpired:
                continue

        if interrupted or (stop_event is not None and stop_event.is_set()):
            self._signal_group(signal.SIGKILL)
            raise KeyboardInterrupt

        out, err, join_timed_out = self._join_pipes()
        if stop_event is not None and stop_event.is_set():
            self._signal_group(signal.SIGKILL)
            raise KeyboardInterrupt
        if self._has_io_errors() or copy_failed or join_timed_out:
            self._signal_group(signal.SIGKILL)
            extra = self._take_io_error_bytes()
            if extra:
                err = err + extra if (not err or err.endswith(b"\n")) else err + b"\n" + extra
            return -1, out, err, False
        if timed_out:
            self._signal_group(signal.SIGKILL)
            return -1, out, err, True
        norm_code = _normalize_exit_code(exit_code)
        if norm_code != 0:
            self._signal_group(signal.SIGKILL)
        return norm_code, out, err, False

    def outputs(self) -> tuple[bytes, bytes]:
        out, err, _ = self._join_pipes()
        return out, err


ProcessStarter = Callable[
    [Sequence[str], dict[str, str] | None, str | None, BinaryIO | None, BinaryIO | None],
    ProcessHandle,
]


def _default_process_starter(
    argv: Sequence[str],
    env: dict[str, str] | None,
    cwd: str | None,
    capture_stdout: BinaryIO | None,
    capture_stderr: BinaryIO | None,
) -> ProcessHandle:
    return _SubprocessHandle(
        argv,
        env=env,
        cwd=cwd,
        capture_stdout=capture_stdout,
        capture_stderr=capture_stderr,
    )


class CommandError(RuntimeError):
    """Raised when a command fails with a disallowed exit code."""

    def __init__(self, message: str, result: RunResult) -> None:
        super().__init__(message)
        self.result = result


@dataclass(slots=True)
class CommandTranscript:
    seq: int
    name: str
    argv: list[str]
    start: str
    end: str
    exit_code: int
    stdout: str = ""
    stdout_file: str = ""
    stderr: str = ""

    def to_dict(self) -> dict[str, object]:
        out: dict[str, object] = {
            "seq": self.seq,
            "name": self.name,
            "argv": self.argv,
            "start": self.start,
            "end": self.end,
            "exit_code": self.exit_code,
        }
        if self.stdout:
            out["stdout"] = self.stdout
        if self.stdout_file:
            out["stdout_file"] = self.stdout_file
        out["stderr"] = self.stderr
        return out


@dataclass(slots=True)
class RunOpts:
    env: list[str] = field(default_factory=list)
    cwd: str | None = None
    capture_stdout: BinaryIO | None = None
    capture_stderr: BinaryIO | None = None
    timeout_s: float | None = None
    allow_exit_codes: list[int] = field(default_factory=list)
    stop_event: threading.Event | None = None


@dataclass(slots=True)
class RunResult:
    seq: int
    transcript_file: str
    exit_code: int
    stdout: bytes
    stderr: bytes
    timed_out: bool = False


def _create_exclusive(path: Path, data: bytes) -> bool:
    """Create path with O_CREAT|O_EXCL and write data. Returns False on EEXIST."""
    flags = os.O_CREAT | os.O_EXCL | os.O_WRONLY
    try:
        fd = os.open(path, flags, 0o644)
    except OSError as exc:
        if exc.errno == errno.EEXIST:
            return False
        raise
    try:
        view = memoryview(data)
        written = 0
        while written < len(view):
            n = os.write(fd, view[written:])
            if n <= 0:
                raise OSError("short write")
            written += n
    finally:
        os.close(fd)
    return True


class Runner:
    """Executes subprocesses without a shell and records redacted JSON transcripts."""

    def __init__(
        self,
        evidence_dir: str | Path,
        *,
        clock: Clock | None = None,
        sleep: SleepFn | None = None,
        process_starter: ProcessStarter | None = None,
    ) -> None:
        self._evidence_dir = Path(evidence_dir)
        self._clock: Clock = clock if clock is not None else _utc_now
        self._sleep: SleepFn = sleep if sleep is not None else time.sleep
        self._starter: ProcessStarter = (
            process_starter if process_starter is not None else _default_process_starter
        )
        self._lock = threading.Lock()
        self._seq = self._scan_max_seq()

    def _scan_max_seq(self) -> int:
        cmds_dir = self._evidence_dir / "commands"
        if not cmds_dir.is_dir():
            return 0
        max_seq = 0
        for entry in cmds_dir.iterdir():
            parts = entry.name.split("-", 1)
            if len(parts) == 2 and parts[0].isdigit():
                val = int(parts[0])
                if val > max_seq:
                    max_seq = val
        return max_seq

    def _next_seq(self) -> int:
        with self._lock:
            self._seq += 1
            return self._seq

    def _build_env(self, extra: Sequence[str]) -> tuple[dict[str, str] | None, list[str]]:
        if not extra:
            return None, _extract_env_secrets(dict(os.environ))
        base = {
            k: v for k, v in os.environ.items() if k not in ("WARP_ACCESS_KEY", "WARP_SECRET_KEY")
        }
        for item in extra:
            if "=" in item:
                k, v = item.split("=", 1)
                base[k] = v
        return base, _extract_env_secrets(base)

    def _write_transcript(
        self,
        name: str,
        argv: Sequence[str],
        start: datetime,
        end: datetime,
        exit_code: int,
        stdout_bytes: bytes,
        stderr_bytes: bytes,
        extra_secrets: Sequence[str],
    ) -> tuple[int, str]:
        cmds_dir = self._evidence_dir / "commands"
        cmds_dir.mkdir(parents=True, exist_ok=True)
        redacted_argv = redact_argv(argv, extra_secrets=extra_secrets)
        redacted_err = redact_text(
            stderr_bytes.decode("utf-8", errors="replace"), extra_secrets=extra_secrets
        )

        while True:
            seq = self._next_seq()
            base_name = f"{seq:04d}-{name}"
            transcript_path = cmds_dir / f"{base_name}.json"
            out_path: Path | None = None
            out_file = ""

            if len(stdout_bytes) > MAX_INLINE_STDOUT_BYTES:
                out_file = f"{base_name}.out"
                out_path = cmds_dir / out_file
                redacted_out_bytes = redact_text(
                    stdout_bytes.decode("utf-8", errors="replace"),
                    extra_secrets=extra_secrets,
                ).encode("utf-8")
                if not _create_exclusive(out_path, redacted_out_bytes):
                    continue

            transcript = CommandTranscript(
                seq=seq,
                name=name,
                argv=redacted_argv,
                start=format_rfc3339_utc(start),
                end=format_rfc3339_utc(end),
                exit_code=exit_code,
                stdout=(
                    ""
                    if out_file
                    else redact_text(
                        stdout_bytes.decode("utf-8", errors="replace"),
                        extra_secrets=extra_secrets,
                    )
                ),
                stdout_file=out_file,
                stderr=redacted_err,
            )
            encoded = (
                json.dumps(transcript.to_dict(), indent=2, ensure_ascii=False) + "\n"
            ).encode("utf-8")
            if not _create_exclusive(transcript_path, encoded):
                if out_path is not None:
                    out_path.unlink(missing_ok=True)
                continue
            return seq, str(Path("commands") / f"{base_name}.json")

    def run(
        self,
        name: str,
        argv: Sequence[str],
        opts: RunOpts | None = None,
    ) -> RunResult:
        if not argv:
            raise ValueError("empty command argv")
        opt = opts if opts is not None else RunOpts()
        env, env_secrets = self._build_env(opt.env)
        start = self._clock().astimezone(UTC)
        timed_out = False
        interrupted = False
        stdout_bytes = b""
        stderr_bytes = b""
        exit_code = -1

        try:
            proc = self._starter(
                argv,
                env,
                opt.cwd,
                opt.capture_stdout,
                opt.capture_stderr,
            )
        except OSError as exc:
            end = self._clock().astimezone(UTC)
            stderr_bytes = str(exc).encode("utf-8", errors="replace")
            seq, rel_file = self._write_transcript(
                name, argv, start, end, -1, b"", stderr_bytes, env_secrets
            )
            res = RunResult(
                seq=seq,
                transcript_file=rel_file,
                exit_code=-1,
                stdout=b"",
                stderr=stderr_bytes,
            )
            if -1 in opt.allow_exit_codes:
                return res
            msg = redact_text(
                f"command {name} (seq {seq}) failed to start: {exc}",
                extra_secrets=env_secrets,
            )
            raise CommandError(msg, res) from exc

        try:
            if isinstance(proc, _SubprocessHandle):
                exit_code, stdout_bytes, stderr_bytes, timed_out = proc.wait_with_timeout(
                    opt.timeout_s, stop_event=opt.stop_event
                )
            else:
                exit_code, stdout_bytes, stderr_bytes, timed_out = proc.wait_with_timeout(
                    opt.timeout_s
                )
        except KeyboardInterrupt:
            interrupted = True
            exit_code = _normalize_exit_code(proc.terminate_group(grace_s=0.1, sleep=self._sleep))
            if isinstance(proc, _SubprocessHandle):
                stdout_bytes, stderr_bytes = proc.outputs()
        exit_code = _normalize_exit_code(exit_code)
        end = self._clock().astimezone(UTC)

        seq, rel_file = self._write_transcript(
            name, argv, start, end, exit_code, stdout_bytes, stderr_bytes, env_secrets
        )
        if interrupted:
            raise KeyboardInterrupt

        res = RunResult(
            seq=seq,
            transcript_file=rel_file,
            exit_code=exit_code,
            stdout=stdout_bytes,
            stderr=stderr_bytes,
            timed_out=timed_out,
        )
        if exit_code != 0 and exit_code not in opt.allow_exit_codes:
            err_text = redact_text(
                stderr_bytes.decode("utf-8", errors="replace"),
                extra_secrets=env_secrets,
            )
            raise CommandError(
                f"command {name} (seq {seq}) exited with code {exit_code}: {err_text}",
                res,
            )
        return res
