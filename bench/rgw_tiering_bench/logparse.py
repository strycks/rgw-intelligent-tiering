# SPDX-License-Identifier: LGPL-2.1-or-later
"""Parser for docker --timestamps logs emitted by agent, ingress, and transitiond."""

from __future__ import annotations

import json
import math
import re
from dataclasses import dataclass, field
from datetime import UTC, datetime, timedelta
from typing import Any, BinaryIO, TextIO

from .io_util import parse_rfc3339_utc

MAX_LOG_LINE_BYTES = 16 * 1024 * 1024  # 16 MiB

_INGRESS_LOG_RE = re.compile(r"^\[([0-9TZ:.\-+]+)\]\s+INGRESS_METRICS:\s*(\{.*\})$")
_RFC3339_NANO_RE = re.compile(
    r"^(\d{4}-\d{2}-\d{2})T(\d{2}:\d{2}:\d{2})(?:\.(\d{1,9}))?(Z|[+-]\d{2}:\d{2})$"
)


def _format_rfc3339_nano(ts_str: str) -> tuple[datetime, str]:
    match = _RFC3339_NANO_RE.match(ts_str)
    if match is None:
        raise ValueError(f"invalid RFC3339 timestamp: {ts_str!r}")
    date_part, time_part, frac, tz_part = match.groups()
    dt = parse_rfc3339_utc(ts_str)
    if tz_part != "Z":
        sign = 1 if tz_part[0] == "+" else -1
        hh = int(tz_part[1:3])
        mm = int(tz_part[4:6])
        offset = timedelta(hours=hh, minutes=mm) * sign
        dt_local = datetime.fromisoformat(f"{date_part}T{time_part}") - offset
        dt_utc = dt_local.replace(tzinfo=UTC)
    else:
        dt_utc = datetime.fromisoformat(f"{date_part}T{time_part}").replace(tzinfo=UTC)
    trimmed_frac = (frac or "").rstrip("0")
    base = dt_utc.strftime("%Y-%m-%dT%H:%M:%S")
    formatted = f"{base}.{trimmed_frac}Z" if trimmed_frac else f"{base}Z"
    return dt, formatted


@dataclass(slots=True)
class ParsedLogEntry:
    timestamp: datetime
    timestamp_str: str
    component: str
    event: str
    payload: dict[str, Any]
    raw: str
    line_num: int

    def to_dict(self) -> dict[str, Any]:
        return {
            "timestamp": self.timestamp_str,
            "component": self.component,
            "event": self.event,
            "payload": self.payload,
            "raw": self.raw,
            "line_num": self.line_num,
        }


@dataclass(slots=True)
class UnparsableLine:
    line_num: int
    raw: str
    reason: str

    def to_dict(self) -> dict[str, Any]:
        return {
            "line_num": self.line_num,
            "raw": self.raw,
            "reason": self.reason,
        }


@dataclass(slots=True)
class ParseResult:
    entries: list[ParsedLogEntry] = field(default_factory=list)
    unparsable: list[UnparsableLine] = field(default_factory=list)

    def to_dict(self) -> dict[str, Any]:
        return {
            "entries": [e.to_dict() for e in self.entries] if self.entries else None,
            "unparsable": [u.to_dict() for u in self.unparsable] if self.unparsable else None,
        }


def _reject_json_constant(token: str) -> Any:
    raise ValueError(f"invalid JSON constant: {token!r}")


def _parse_finite_float(text: str) -> float:
    val = float(text)
    if not math.isfinite(val):
        raise ValueError(f"float overflows float64: {text}")
    return val


def _parse_finite_int(text: str) -> int:
    # Keep integers above 2^53 exact (documented in ADR 0008), but reject float64 overflow.
    if len(text.lstrip("-")) > 308:
        try:
            fval = float(text)
        except OverflowError as exc:
            raise ValueError(f"number overflows float64: {text}") from exc
        if not math.isfinite(fval):
            raise ValueError(f"number overflows float64: {text}")
    return int(text)


def _decode_log_json(text: str) -> Any:
    return json.loads(
        text,
        parse_constant=_reject_json_constant,
        parse_float=_parse_finite_float,
        parse_int=_parse_finite_int,
    )


def parse_log_line(
    line: str, component: str, line_num: int
) -> tuple[ParsedLogEntry | None, UnparsableLine | None]:
    """Parse one line from 'docker logs --timestamps' for agent, ingress, or transitiond."""
    clean = line.rstrip("\r\n")
    if not clean.strip():
        return None, None

    space_idx = clean.find(" ")
    if space_idx == -1:
        return None, UnparsableLine(
            line_num=line_num,
            raw=clean,
            reason="missing space separating docker timestamp from payload",
        )

    ts_str = clean[:space_idx]
    payload_str = clean[space_idx + 1 :].strip()

    try:
        ts, ts_formatted = _format_rfc3339_nano(ts_str)
    except ValueError as exc:
        return None, UnparsableLine(
            line_num=line_num,
            raw=clean,
            reason=f"invalid timestamp {ts_str!r}: {exc}",
        )

    if component == "ingress":
        match = _INGRESS_LOG_RE.match(payload_str)
        if match is None:
            return None, UnparsableLine(
                line_num=line_num,
                raw=clean,
                reason="does not match INGRESS_METRICS format",
            )
        json_str = match.group(2)
        try:
            payload = _decode_log_json(json_str)
        except (json.JSONDecodeError, ValueError) as exc:
            return None, UnparsableLine(
                line_num=line_num,
                raw=clean,
                reason=f"invalid JSON in ingress payload: {exc}",
            )
        if not isinstance(payload, dict):
            return None, UnparsableLine(
                line_num=line_num,
                raw=clean,
                reason="ingress JSON payload is not an object",
            )
        return (
            ParsedLogEntry(
                timestamp=ts,
                timestamp_str=ts_formatted,
                component=component,
                event="ingress_metrics",
                payload=payload,
                raw=clean,
                line_num=line_num,
            ),
            None,
        )

    if component in ("agent", "transitiond"):
        try:
            payload = _decode_log_json(payload_str)
        except (json.JSONDecodeError, ValueError) as exc:
            return None, UnparsableLine(
                line_num=line_num,
                raw=clean,
                reason=f"invalid JSON payload: {exc}",
            )
        if not isinstance(payload, dict):
            return None, UnparsableLine(
                line_num=line_num,
                raw=clean,
                reason="JSON payload is not an object",
            )
        if "event" not in payload:
            return None, UnparsableLine(
                line_num=line_num,
                raw=clean,
                reason="missing 'event' field in JSON payload",
            )
        event_val = payload["event"]
        if not isinstance(event_val, str) or not event_val:
            return None, UnparsableLine(
                line_num=line_num,
                raw=clean,
                reason="'event' field is not a non-empty string",
            )
        return (
            ParsedLogEntry(
                timestamp=ts,
                timestamp_str=ts_formatted,
                component=component,
                event=event_val,
                payload=payload,
                raw=clean,
                line_num=line_num,
            ),
            None,
        )

    return None, UnparsableLine(
        line_num=line_num,
        raw=clean,
        reason=f"unknown component {component!r}",
    )


def parse_reader(reader: TextIO | BinaryIO, component: str) -> ParseResult:
    """Parse all lines from a text or binary stream with a 16 MiB per-line limit."""
    res = ParseResult()
    line_num = 0
    while True:
        raw_line = reader.readline(MAX_LOG_LINE_BYTES + 1)
        if not raw_line:
            break
        line_num += 1
        if isinstance(raw_line, bytes):
            if len(raw_line) > MAX_LOG_LINE_BYTES:
                raise ValueError(f"line {line_num}: exceeds 16 MiB")
            line = raw_line.decode("utf-8", errors="replace")
        else:
            if len(raw_line.encode("utf-8")) > MAX_LOG_LINE_BYTES:
                raise ValueError(f"line {line_num}: exceeds 16 MiB")
            line = raw_line
        entry, unparsable = parse_log_line(line, component, line_num)
        if entry is not None:
            res.entries.append(entry)
        if unparsable is not None:
            res.unparsable.append(unparsable)
    return res
