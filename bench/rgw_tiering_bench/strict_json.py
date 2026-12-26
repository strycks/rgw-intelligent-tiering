# SPDX-License-Identifier: LGPL-2.1-or-later
"""Strict JSON decoding and Go duration parsing helpers."""

from __future__ import annotations

import json
import re
from typing import Any

_INT64_MIN = -(1 << 63)
_INT64_MAX = (1 << 63) - 1

# Matches Go's time.ParseDuration syntax (e.g., "1s", "5m", "1h30m", "250ms", "1.5s", "10µs").
_DURATION_TOKEN_RE = re.compile(r"([0-9]+(?:\.[0-9]*)?|\.[0-9]+)(ns|us|µs|μs|ms|s|m|h)")
_UNIT_NS: dict[str, int] = {
    "ns": 1,
    "us": 1_000,
    "µs": 1_000,
    "μs": 1_000,
    "ms": 1_000_000,
    "s": 1_000_000_000,
    "m": 60 * 1_000_000_000,
    "h": 3600 * 1_000_000_000,
}


class StrictJSONError(ValueError):
    """Raised when a JSON document violates strict schema rules."""


def _reject_constant(token: str) -> Any:
    raise StrictJSONError(f"invalid JSON syntax: invalid constant {token!r}")


def _reject_duplicate_pairs(pairs: list[tuple[str, Any]]) -> dict[str, Any]:
    obj: dict[str, Any] = {}
    for key, val in pairs:
        if key in obj:
            raise StrictJSONError(f"duplicate field {key!r}")
        obj[key] = val
    return obj


def _check_no_null(value: Any, path: str) -> None:
    if value is None:
        if not path:
            raise StrictJSONError("top-level null value is not allowed")
        raise StrictJSONError(f"null value is not allowed at {path!r}")
    if isinstance(value, dict):
        for key, child in value.items():
            child_path = f"{path}.{key}" if path else str(key)
            _check_no_null(child, child_path)
    elif isinstance(value, list):
        for idx, child in enumerate(value):
            _check_no_null(child, f"{path}[{idx}]")


def parse_strict_json(raw: bytes | str, *, reject_null: bool = True) -> Any:
    """Decode exactly one JSON value with Go-compatible number rules.

    Differences from stdlib json.loads:
    - Invalid UTF-8 bytes are replaced with U+FFFD, matching Go's encoding/json.
    - Duplicate object keys are rejected (stricter than Go, matching repo ADR 0002).
    - Key matching by callers is case-sensitive (stricter than Go, matching repo ADR 0002).
    - NaN, Infinity and -Infinity are rejected, matching Go.
    - Trailing tokens after the first JSON value are rejected with an explicit error.
    - Explicit null values are rejected anywhere when reject_null is True.
    """
    text = raw.decode("utf-8", errors="replace") if isinstance(raw, (bytes, bytearray)) else raw
    stripped = text.strip()
    if not stripped:
        raise StrictJSONError("JSON data is empty")

    decoder = json.JSONDecoder(
        object_pairs_hook=_reject_duplicate_pairs,
        parse_constant=_reject_constant,
    )
    try:
        value, end_idx = decoder.raw_decode(stripped)
    except StrictJSONError:
        raise
    except json.JSONDecodeError as exc:
        raise StrictJSONError(f"invalid JSON syntax: {exc}") from exc

    trailing = stripped[end_idx:].strip()
    if trailing:
        raise StrictJSONError(f"trailing tokens found after JSON: {trailing}")

    if reject_null:
        _check_no_null(value, "")
    return value


def require_object(value: Any, path: str = "root") -> dict[str, Any]:
    if not isinstance(value, dict):
        raise StrictJSONError(f"{path}: expected object, got {type(value).__name__}")
    return value


def check_no_unknown_keys(obj: dict[str, Any], allowed: set[str], path: str = "") -> None:
    for key in obj:
        if key not in allowed:
            full = f"{path}.{key}" if path else key
            raise StrictJSONError(f"unknown field {full!r}")


def require_str(obj: dict[str, Any], key: str, default: str | None = None) -> str:
    if key not in obj:
        if default is not None:
            return default
        raise StrictJSONError(f"missing required field {key!r}")
    val = obj[key]
    if not isinstance(val, str):
        raise StrictJSONError(f"field {key!r}: expected string, got {type(val).__name__}")
    return val


def require_int(obj: dict[str, Any], key: str, default: int | None = None) -> int:
    if key not in obj:
        if default is not None:
            return default
        raise StrictJSONError(f"missing required field {key!r}")
    val = obj[key]
    # Reject bool (subclass of int in Python) and float (including 1e3 / 100.0) to match Go.
    if type(val) is not int:
        raise StrictJSONError(
            f"cannot unmarshal {type(val).__name__} {val!r} into integer field {key!r}"
        )
    if val < _INT64_MIN or val > _INT64_MAX:
        raise StrictJSONError(f"integer {val} overflows int64 for field {key!r}")
    return val


def require_str_list(obj: dict[str, Any], key: str, *, required: bool = True) -> list[str] | None:
    if key not in obj:
        if required:
            return None
        return []
    val = obj[key]
    if not isinstance(val, list):
        raise StrictJSONError(f"field {key!r}: expected array, got {type(val).__name__}")
    for i, item in enumerate(val):
        if not isinstance(item, str):
            raise StrictJSONError(f"field {key}[{i}]: expected string, got {type(item).__name__}")
    return list(val)


def parse_go_duration_ns(text: str) -> int:
    """Parse a Go time.ParseDuration string into nanoseconds."""
    if not text:
        raise ValueError(f"invalid duration {text!r}")
    s = text
    neg = False
    if s[0] in ("-", "+"):
        neg = s[0] == "-"
        s = s[1:]
    if not s:
        raise ValueError(f"invalid duration {text!r}")
    if s == "0":
        return 0

    pos = 0
    total = 0
    while pos < len(s):
        match = _DURATION_TOKEN_RE.match(s, pos)
        if match is None:
            raise ValueError(f"invalid duration {text!r}")
        num_str, unit = match.group(1), match.group(2)
        unit_ns = _UNIT_NS[unit]
        if "." in num_str:
            whole_str, frac_str = num_str.split(".", 1)
            whole = int(whole_str) if whole_str else 0
            frac_val = 0
            if frac_str:
                frac_val = int(frac_str) * unit_ns // (10 ** len(frac_str))
            total += whole * unit_ns + frac_val
        else:
            total += int(num_str) * unit_ns
        if total > _INT64_MAX + 1:
            raise ValueError(f"duration overflows int64: {text!r}")
        pos = match.end()

    if neg:
        if total > _INT64_MAX + 1:
            raise ValueError(f"duration overflows int64: {text!r}")
        return -total
    if total > _INT64_MAX:
        raise ValueError(f"duration overflows int64: {text!r}")
    return total
