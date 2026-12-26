# SPDX-License-Identifier: LGPL-2.1-or-later
"""Phase timeline recording and reading for phases.jsonl."""

from __future__ import annotations

import json
import threading
from collections.abc import Callable
from dataclasses import dataclass
from datetime import UTC, datetime
from pathlib import Path
from typing import Any

from .io_util import format_rfc3339_utc, format_rfc3339_utc_ns, parse_rfc3339_utc_ns

MAX_PHASE_LINE_BYTES = 16 * 1024 * 1024  # 16 MiB

Clock = Callable[[], datetime]


def _utc_now() -> datetime:
    return datetime.now(UTC)


def _optional_str_field(data: dict[str, Any], key: str) -> str:
    if key not in data:
        return ""
    val = data[key]
    if not isinstance(val, str):
        raise ValueError(f"field {key!r} must be a string, got {type(val).__name__}")
    return val


@dataclass(slots=True)
class PhaseRecord:
    phase: str
    ts: datetime | None = None
    event: str = ""
    status: str = ""
    name: str = ""
    ts_ns: int | None = None

    def to_dict(self) -> dict[str, Any]:
        out: dict[str, Any] = {"phase": self.phase}
        if self.event:
            out["event"] = self.event
        if self.ts_ns is not None:
            out["ts"] = format_rfc3339_utc_ns(self.ts_ns)
        else:
            ts = self.ts if self.ts is not None else _utc_now()
            out["ts"] = format_rfc3339_utc(ts)
        if self.status:
            out["status"] = self.status
        if self.name:
            out["name"] = self.name
        return out


class Recorder:
    """Thread-safe appender for <run_dir>/phases.jsonl."""

    def __init__(self, run_dir: str | Path, *, clock: Clock | None = None) -> None:
        self._path = Path(run_dir) / "phases.jsonl"
        self._lock = threading.Lock()
        self._clock: Clock = clock if clock is not None else _utc_now

    @property
    def path(self) -> Path:
        return self._path

    def record(self, rec: PhaseRecord) -> None:
        with self._lock:
            ts_ns = rec.ts_ns
            ts = self._clock().astimezone(UTC) if rec.ts is None else rec.ts.astimezone(UTC)
            payload_rec = PhaseRecord(
                phase=rec.phase,
                ts=ts,
                event=rec.event,
                status=rec.status,
                name=rec.name,
                ts_ns=ts_ns,
            )
            encoded = json.dumps(payload_rec.to_dict(), separators=(",", ":"), ensure_ascii=False)
            self._path.parent.mkdir(parents=True, exist_ok=True)
            with self._path.open("ab") as fh:
                fh.write((encoded + "\n").encode("utf-8"))

    def start_phase(self, phase: str) -> None:
        self.record(PhaseRecord(phase=phase, event="start"))

    def end_phase(self, phase: str, status: str) -> None:
        self.record(PhaseRecord(phase=phase, event="end", status=status))

    def mark(self, name: str) -> None:
        self.record(PhaseRecord(phase="mark", name=name))


def read_all(path: str | Path) -> list[PhaseRecord]:
    """Read all records from phases.jsonl.

    Returns an empty list when the file does not exist. Rejects lines over 16 MiB
    and reports parse failures as '<path>:<line>: <err>'.
    """
    p = Path(path)
    try:
        fh = p.open("rb")
    except FileNotFoundError:
        return []
    except OSError as exc:
        raise OSError(f"{p}: {exc}") from exc

    records: list[PhaseRecord] = []
    with fh:
        line_num = 0
        while True:
            raw_line = fh.readline(MAX_PHASE_LINE_BYTES + 1)
            if not raw_line:
                break
            line_num += 1
            if len(raw_line) > MAX_PHASE_LINE_BYTES:
                raise ValueError(f"{p}:{line_num}: line exceeds 16 MiB")
            stripped = raw_line.strip()
            if not stripped:
                continue
            try:
                data = json.loads(stripped.decode("utf-8"))
                if not isinstance(data, dict):
                    raise ValueError("expected JSON object")
                ts_val = data.get("ts")
                if not isinstance(ts_val, str):
                    raise ValueError("missing or invalid 'ts' field")
                dt, ts_ns = parse_rfc3339_utc_ns(ts_val)
                records.append(
                    PhaseRecord(
                        phase=_optional_str_field(data, "phase"),
                        ts=dt,
                        event=_optional_str_field(data, "event"),
                        status=_optional_str_field(data, "status"),
                        name=_optional_str_field(data, "name"),
                        ts_ns=ts_ns,
                    )
                )
            except (UnicodeDecodeError, ValueError) as exc:
                raise ValueError(f"{p}:{line_num}: {exc}") from exc
    return records


def get_last_phase_bounds_ns(
    records: list[PhaseRecord], phase: str
) -> tuple[int | None, int | None, str, bool]:
    """Return (start_ns, end_ns, status, found) for the last completed pair of phase."""
    last_start_ns: int | None = None
    last_end_ns: int | None = None
    last_status = ""
    has_start = False
    has_end = False

    for rec in records:
        if rec.phase != phase:
            continue
        if rec.event == "start":
            last_start_ns = rec.ts_ns
            has_start = True
            has_end = False
            last_end_ns = None
            last_status = ""
        elif rec.event == "end" and has_start:
            last_end_ns = rec.ts_ns
            last_status = rec.status
            has_end = True

    if has_start and has_end:
        return last_start_ns, last_end_ns, last_status, True
    return None, None, "", False


def get_last_phase_bounds(
    records: list[PhaseRecord], phase: str
) -> tuple[datetime | None, datetime | None, str, bool]:
    """Return (start, end, status, found) for the last completed start/end pair of phase."""
    last_start: datetime | None = None
    last_end: datetime | None = None
    last_status = ""
    has_start = False
    has_end = False

    for rec in records:
        if rec.phase != phase:
            continue
        if rec.event == "start":
            last_start = rec.ts
            has_start = True
            has_end = False
            last_end = None
            last_status = ""
        elif rec.event == "end" and has_start:
            last_end = rec.ts
            last_status = rec.status
            has_end = True

    if has_start and has_end:
        return last_start, last_end, last_status, True
    return None, None, "", False
