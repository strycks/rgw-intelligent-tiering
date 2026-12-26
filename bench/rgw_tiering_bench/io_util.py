# SPDX-License-Identifier: LGPL-2.1-or-later
"""Atomic file I/O, manifest updates, and RFC3339 UTC timestamp helpers."""

from __future__ import annotations

import json
import os
import tempfile
from datetime import UTC, datetime, timedelta
from pathlib import Path
from typing import Any

_EPOCH_UTC = datetime(1970, 1, 1, tzinfo=UTC)
_NS_PER_SEC = 1_000_000_000


def format_rfc3339_utc(dt: datetime) -> str:
    """Format a datetime as UTC RFC3339, omitting trailing fractional zeros like Go."""
    utc_dt = dt.replace(tzinfo=UTC) if dt.tzinfo is None else dt.astimezone(UTC)
    base = utc_dt.strftime("%Y-%m-%dT%H:%M:%S")
    if utc_dt.microsecond:
        frac = f"{utc_dt.microsecond:06d}".rstrip("0")
        return f"{base}.{frac}Z"
    return f"{base}Z"


def format_rfc3339_utc_ns(ts_ns: int) -> str:
    """Format epoch nanoseconds as UTC RFC3339, omitting trailing fractional zeros."""
    secs, sub_ns = divmod(ts_ns, _NS_PER_SEC)
    utc_dt = _EPOCH_UTC + timedelta(seconds=secs)
    base = utc_dt.strftime("%Y-%m-%dT%H:%M:%S")
    if sub_ns:
        frac = f"{sub_ns:09d}".rstrip("0")
        return f"{base}.{frac}Z"
    return f"{base}Z"


def _split_fraction_and_tz(text: str) -> tuple[str, str, str]:
    normalized = text
    if normalized.endswith(("Z", "z")):
        normalized = normalized[:-1] + "+00:00"
    if "." not in normalized:
        return normalized, "", ""
    head, tail = normalized.split(".", 1)
    tz_pos = -1
    for marker in ("+", "-"):
        idx = tail.find(marker)
        if idx != -1 and (tz_pos == -1 or idx < tz_pos):
            tz_pos = idx
    if tz_pos == -1:
        return head, tail, ""
    return head, tail[:tz_pos], tail[tz_pos:]


def parse_rfc3339_utc_ns(text: str) -> tuple[datetime, int]:
    """Parse an RFC3339 timestamp string into (UTC datetime, epoch nanoseconds)."""
    head, frac, tz = _split_fraction_and_tz(text)
    if frac and not frac.isdigit():
        raise ValueError(f"invalid fractional seconds in timestamp: {text!r}")
    sub_ns = int(frac[:9].ljust(9, "0")) if frac else 0
    sub_us = sub_ns // 1_000
    base_str = f"{head}{tz}" if tz else head
    base_dt = datetime.fromisoformat(base_str)
    if base_dt.tzinfo is None:
        raise ValueError(f"timestamp missing timezone: {text!r}")
    base_utc = base_dt.astimezone(UTC)
    delta = base_utc - _EPOCH_UTC
    whole_secs = (delta.days * 86400) + delta.seconds
    epoch_ns = whole_secs * _NS_PER_SEC + sub_ns
    return base_utc.replace(microsecond=sub_us), epoch_ns


def parse_rfc3339_utc(text: str) -> datetime:
    """Parse an RFC3339 timestamp string into a timezone-aware UTC datetime."""
    dt, _ = parse_rfc3339_utc_ns(text)
    return dt


def atomic_write_bytes(path: str | Path, data: bytes) -> None:
    """Atomically write bytes to path using a temp file in the same directory."""
    target = Path(path)
    target.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp_name = tempfile.mkstemp(prefix=f".{target.name}.tmp-", dir=target.parent)
    tmp_path = Path(tmp_name)
    try:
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
        os.replace(tmp_path, target)
    except BaseException:
        tmp_path.unlink(missing_ok=True)
        raise


def atomic_write_json(path: str | Path, obj: Any, *, indent: int | None = 2) -> None:
    """Serialize obj as UTF-8 JSON with a trailing newline and write atomically."""
    if indent is None:
        payload = json.dumps(obj, separators=(",", ":"), ensure_ascii=False)
    else:
        payload = json.dumps(obj, indent=indent, ensure_ascii=False)
    atomic_write_bytes(path, (payload + "\n").encode("utf-8"))


def update_manifest(run_dir: str | Path, updates: dict[str, Any]) -> dict[str, Any]:
    """Read existing manifest.json, merge updates, and write atomically.

    Matches Go warp/warp.go: fails if manifest.json does not exist, sorts keys,
    and omits a trailing newline.
    """
    manifest_path = Path(run_dir) / "manifest.json"
    raw = json.loads(manifest_path.read_text(encoding="utf-8"))
    if not isinstance(raw, dict):
        raise ValueError(f"{manifest_path}: expected JSON object")
    current: dict[str, Any] = dict(raw)
    current.update(updates)
    payload = json.dumps(current, indent=2, sort_keys=True, ensure_ascii=False)
    atomic_write_bytes(manifest_path, payload.encode("utf-8"))
    return current
