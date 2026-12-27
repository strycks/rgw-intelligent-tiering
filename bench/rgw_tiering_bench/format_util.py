# SPDX-License-Identifier: LGPL-2.1-or-later
"""Go-compatible timestamp, float, JSON, CSV, validation, and atomic publish helpers."""

from __future__ import annotations

import errno
import json
import math
import os
import re
import shutil
import struct
import sys
from collections.abc import Callable, Sequence
from datetime import UTC, datetime, timedelta
from pathlib import Path
from typing import Any, TextIO

_EPOCH = datetime(1970, 1, 1, tzinfo=UTC)
_RFC3339_RE = re.compile(
    r"^(\d{4}-\d{2}-\d{2})T(\d{2}:\d{2}:\d{2})(?:\.(\d{1,9}))?(Z|z|[+-]\d{2}:\d{2})$"
)
_INT64_MIN = -(1 << 63)
_INT64_MAX = (1 << 63) - 1
_FLOAT_MAX_INT64_EXCL = float(1 << 63)  # 2^63 is exact in IEEE 754 binary64.

RenameFn = Callable[[str, str], None]
RemoveAllFn = Callable[[str], None]


def parse_rfc3339_ns(text: str) -> int:
    """Parse an RFC3339 timestamp string into UTC nanoseconds since Unix epoch."""
    match = _RFC3339_RE.match(text)
    if match is None:
        raise ValueError(f"invalid RFC3339 timestamp: {text!r}")
    date_part, time_part, frac, tz_part = match.groups()
    base = datetime.fromisoformat(f"{date_part}T{time_part}").replace(tzinfo=UTC)
    if tz_part not in ("Z", "z"):
        sign = 1 if tz_part[0] == "+" else -1
        hh = int(tz_part[1:3])
        mm = int(tz_part[4:6])
        if hh > 23 or mm > 59:
            raise ValueError(f"invalid timezone offset in {text!r}")
        base = base - sign * timedelta(hours=hh, minutes=mm)
    delta = base - _EPOCH
    sec = delta.days * 86_400 + delta.seconds
    nsec = int(frac.ljust(9, "0")) if frac else 0
    return sec * 1_000_000_000 + nsec


def format_rfc3339_ns(epoch_ns: int) -> str:
    """Format UTC nanoseconds since Unix epoch like Go's time.RFC3339Nano."""
    sec, nsec = divmod(epoch_ns, 1_000_000_000)
    dt = _EPOCH + timedelta(seconds=sec)
    base = dt.strftime("%Y-%m-%dT%H:%M:%S")
    if nsec:
        frac = f"{nsec:09d}".rstrip("0")
        return f"{base}.{frac}Z"
    return f"{base}Z"


def duration_seconds(diff_ns: int) -> float:
    """Convert a nanosecond duration to float seconds matching Go's time.Duration.Seconds."""
    sign = -1 if diff_ns < 0 else 1
    abs_ns = -diff_ns if diff_ns < 0 else diff_ns
    sec, rem_ns = divmod(abs_ns, 1_000_000_000)
    return float(sign * sec) + float(sign * rem_ns) / 1e9


def parse_epoch_float_ns(epoch_float: float) -> int:
    """Parse a Prometheus Unix timestamp float matching Go's parseEpochFloat."""
    s = f"{epoch_float:.6f}".rstrip("0")
    if s.endswith("."):
        s = s[:-1]
    parts = s.split(".", 1)
    sec = int(parts[0])
    nsec = 0
    if len(parts) > 1:
        frac = parts[1]
        frac = frac[:9] if len(frac) > 9 else frac + "0" * (9 - len(frac))
        nsec = int(frac)
    return sec * 1_000_000_000 + nsec


def go_math_round(val: float) -> float:
    """Round half away from zero bit-identically to Go's math.Round."""
    mask = 0x7FF
    shift = 52
    bias = 1023
    sign_mask = 1 << 63
    frac_mask = (1 << shift) - 1
    half_mask = 1 << (shift - 1)
    one = bias << shift

    (bits,) = struct.unpack("<Q", struct.pack("<d", val))
    exp = (bits >> shift) & mask
    if exp < bias:
        bits &= sign_mask
        if exp == bias - 1:
            bits |= one
    elif exp < bias + shift:
        e = exp - bias
        bits = (bits + (half_mask >> e)) & 0xFFFFFFFFFFFFFFFF
        bits &= ~(frac_mask >> e)
    result: float = struct.unpack("<d", struct.pack("<Q", bits))[0]
    return result


def format_float3(val: float) -> str:
    """Format a float to 3 decimal places rounded half-away-from-zero, avoiding -0.000."""
    rounded = go_math_round(val * 1000.0) / 1000.0
    if abs(rounded) < 1e-9:
        rounded = 0.0
    return f"{rounded:.3f}"


def format_t_s(val: float) -> str:
    """Format elapsed seconds with Go's fmt.Sprintf('%.3f', val) (round half-to-even)."""
    return f"{val:.3f}"


def format_float_shortest_f(val: float) -> str:
    """Format a finite float64 matching Go's strconv.FormatFloat(val, 'f', -1, 64)."""
    if not math.isfinite(val):
        raise ValueError(f"non-finite float: {val!r}")
    s = repr(val)
    if "e" not in s and "E" not in s:
        if s.endswith(".0"):
            return s[:-2]
        return s
    neg = s.startswith("-")
    if neg:
        s = s[1:]
    mantissa, exp_str = s.lower().split("e", 1)
    exp = int(exp_str)
    if "." in mantissa:
        whole, frac = mantissa.split(".", 1)
        digits = whole + frac
        dot_pos = len(whole) + exp
    else:
        digits = mantissa
        dot_pos = len(mantissa) + exp

    if dot_pos <= 0:
        out = "0." + ("0" * (-dot_pos)) + digits
    elif dot_pos >= len(digits):
        out = digits + ("0" * (dot_pos - len(digits)))
    else:
        out = digits[:dot_pos] + "." + digits[dot_pos:]
    return ("-" + out) if neg else out


def _go_format_json_float(val: float) -> str:
    """Format a float64 matching Go's encoding/json floatEncoder."""
    if not math.isfinite(val):
        raise ValueError(f"json: unsupported value: {val!r}")
    if val == 0.0:
        return "-0" if math.copysign(1.0, val) < 0 else "0"
    abs_val = abs(val)
    if 1e-6 <= abs_val < 1e21:
        return format_float_shortest_f(val)
    s = repr(val)
    neg = s.startswith("-")
    if neg:
        s = s[1:]
    mantissa, exp_str = s.lower().split("e", 1)
    if mantissa.endswith(".0"):
        mantissa = mantissa[:-2]
    exp = int(exp_str)
    sign = "-" if exp < 0 else "+"
    # Go's encoding/json strips the leading zero from negative single-digit exponents (e.g. 1e-7).
    exp_digits = str(abs(exp)) if exp < 0 else f"{abs(exp):02d}"
    return f"{'-' if neg else ''}{mantissa}e{sign}{exp_digits}"


def _go_escape_html(text: str) -> str:
    return text.replace("<", "\\u003c").replace(">", "\\u003e").replace("&", "\\u0026")


def _encode_go_json(obj: Any, indent: int | None, level: int, *, sort_keys: bool) -> str:
    if obj is None:
        return "null"
    if isinstance(obj, bool):
        return "true" if obj else "false"
    if isinstance(obj, int):
        return str(obj)
    if isinstance(obj, float):
        return _go_format_json_float(obj)
    if isinstance(obj, str):
        return _go_escape_html(json.dumps(obj, ensure_ascii=False))
    if isinstance(obj, list):
        if not obj:
            return "[]"
        if indent is None:
            return (
                "[" + ",".join(_encode_go_json(x, None, 0, sort_keys=sort_keys) for x in obj) + "]"
            )
        pad_in = " " * (indent * (level + 1))
        pad_out = " " * (indent * level)
        items = [
            f"{pad_in}{_encode_go_json(x, indent, level + 1, sort_keys=sort_keys)}" for x in obj
        ]
        return "[\n" + ",\n".join(items) + "\n" + pad_out + "]"
    if isinstance(obj, dict):
        if not obj:
            return "{}"
        items_iter = sorted(obj.items(), key=lambda kv: str(kv[0])) if sort_keys else obj.items()
        if indent is None:
            pairs = [
                f"{_encode_go_json(str(k), None, 0, sort_keys=sort_keys)}:"
                f"{_encode_go_json(v, None, 0, sort_keys=sort_keys)}"
                for k, v in items_iter
            ]
            return "{" + ",".join(pairs) + "}"
        pad_in = " " * (indent * (level + 1))
        pad_out = " " * (indent * level)
        pairs = [
            f"{pad_in}{_encode_go_json(str(k), indent, level + 1, sort_keys=sort_keys)}: "
            f"{_encode_go_json(v, indent, level + 1, sort_keys=sort_keys)}"
            for k, v in items_iter
        ]
        return "{\n" + ",\n".join(pairs) + "\n" + pad_out + "}"
    raise TypeError(f"unsupported JSON type: {type(obj).__name__}")


def go_json_dumps(obj: Any, *, indent: int | None = None, sort_keys: bool = False) -> str:
    """Serialize JSON matching Go's encoding/json (HTML escaping, float format, UTF-8)."""
    return _encode_go_json(obj, indent, 0, sort_keys=sort_keys)


def format_flatten_number(val: int | float) -> str:
    """Format a JSON number for component CSV columns matching Go's flattenMap."""
    if type(val) is int:
        if _INT64_MIN <= val <= _INT64_MAX:
            return str(val)
        return format_float_shortest_f(float(val))
    fval = float(val)
    if -_FLOAT_MAX_INT64_EXCL <= fval < _FLOAT_MAX_INT64_EXCL and fval == int(fval):
        return str(int(fval))
    return format_float_shortest_f(fval)


def _needs_csv_quotes(field: str) -> bool:
    return any(ch in field for ch in (",", '"', "\r", "\n")) or (bool(field) and field[0].isspace())


def write_csv_row(stream: TextIO, row: Sequence[str]) -> None:
    """Write one CSV row matching Go's encoding/csv (minimal quotes, LF terminator)."""
    encoded: list[str] = []
    for field in row:
        if _needs_csv_quotes(field):
            encoded.append('"' + field.replace('"', '""') + '"')
        else:
            encoded.append(field)
    stream.write(",".join(encoded) + "\n")


def parse_json_lenient(raw: bytes | str) -> Any:
    """Parse JSON allowing unknown fields and nulls, rejecting NaN/Infinity like Go."""

    def _reject_const(token: str) -> Any:
        raise ValueError(f"invalid JSON constant {token!r}")

    text = raw.decode("utf-8", errors="replace") if isinstance(raw, (bytes, bytearray)) else raw
    stripped = text.strip()
    if not stripped:
        raise ValueError("unexpected end of JSON input")
    decoder = json.JSONDecoder(parse_constant=_reject_const)
    value, end_idx = decoder.raw_decode(stripped)
    trailing = stripped[end_idx:].strip()
    if trailing:
        raise ValueError(f"invalid trailing data after JSON: {trailing!r}")
    return value


def validate_positive_int_field(
    obj: dict[str, Any], key: str, path: str, violations: list[str]
) -> int | None:
    """Validate that key is present (non-null) and is a JSON integer > 0."""
    if key not in obj or obj[key] is None:
        violations.append(f"{path}: field {key} missing")
        return None
    val = obj[key]
    if type(val) is int and 0 < val <= _INT64_MAX:
        return val
    violations.append(f"{path}: field {key} invalid: must be integer > 0")
    return None


def validate_storage_classes(
    obj: dict[str, Any], path: str, violations: list[str]
) -> list[str] | None:
    """Validate storage_classes: array of >= 2 non-empty unique strings."""
    if "storage_classes" not in obj or obj["storage_classes"] is None:
        violations.append(f"{path}: field storage_classes missing")
        return None
    val = obj["storage_classes"]
    if not isinstance(val, list) or not all(isinstance(x, str) for x in val):
        violations.append(f"{path}: field storage_classes invalid: must be array of strings")
        return None
    if len(val) < 2:
        violations.append(f"{path}: field storage_classes invalid: must have at least 2 elements")
        return None
    seen: set[str] = set()
    has_empty = False
    has_dup = False
    for sc in val:
        if sc == "":
            has_empty = True
        if sc in seen:
            has_dup = True
        seen.add(sc)
    if has_empty:
        violations.append(f"{path}: field storage_classes invalid: element must not be empty")
    if has_dup:
        violations.append(f"{path}: field storage_classes invalid: duplicate element found")
    if has_empty or has_dup:
        return None
    return list(val)


def validate_target_storage_class(
    obj: dict[str, Any],
    storage_classes: list[str] | None,
    raw_sc_present: bool,
    raw_sc_list: list[str],
    path: str,
    violations: list[str],
) -> str | None:
    """Validate target_storage_class: non-empty string present in storage_classes."""
    if "target_storage_class" not in obj or obj["target_storage_class"] is None:
        violations.append(f"{path}: field target_storage_class missing")
        return None
    val = obj["target_storage_class"]
    if not isinstance(val, str):
        violations.append(f"{path}: field target_storage_class invalid: must be string")
        return None
    if val == "":
        violations.append(f"{path}: field target_storage_class invalid: must not be empty")
        return None
    check_list = storage_classes if storage_classes is not None else raw_sc_list
    if raw_sc_present and val not in check_list:
        violations.append(f"{path}: field target_storage_class invalid: not in storage_classes")
        return None
    return val


def is_enoent(exc: OSError) -> bool:
    return exc.errno == errno.ENOENT or isinstance(exc, FileNotFoundError)


def default_remove_all(path: str) -> None:
    """Remove a file or directory tree if it exists (no-op for ENOENT)."""
    try:
        st = os.lstat(path)
    except FileNotFoundError:
        return
    if os.path.isdir(path) and not os.path.islink(path) and st.st_mode:
        shutil.rmtree(path)
    else:
        os.unlink(path)


def remove_tmp_with_error(tmp_dir: str, orig_err: str, remove_all_fn: RemoveAllFn) -> str:
    """Remove tmp_dir on failure; append cleanup failure if removal fails."""
    try:
        remove_all_fn(tmp_dir)
    except OSError as rm_err:
        if not is_enoent(rm_err):
            return f"{orig_err}\nfailed to remove tmp directory {tmp_dir}: {rm_err}"
    return orig_err


def publish_dir_swap(
    tmp_dir: str,
    out_dir: str,
    *,
    rename_fn: RenameFn,
    remove_all_fn: RemoveAllFn,
    stderr: TextIO | None = None,
) -> str | None:
    """Atomically swap tmp_dir into out_dir, returning an error message or None on success.

    Callers check cancellation before calling this helper; the CLI does not raise
    KeyboardInterrupt inside the swap itself.
    """
    err_stream = stderr if stderr is not None else sys.stderr
    parent_dir = os.path.dirname(out_dir) or "."
    base_name = os.path.basename(out_dir)
    old_dir = os.path.join(parent_dir, f"{base_name}.old-{os.getpid()}")

    has_old_out = False
    try:
        os.lstat(out_dir)
        has_old_out = True
    except FileNotFoundError:
        has_old_out = False
    except OSError as exc:
        return remove_tmp_with_error(tmp_dir, f"failed to stat {out_dir}: {exc}", remove_all_fn)

    if has_old_out:
        try:
            rename_fn(out_dir, old_dir)
        except OSError as exc:
            return remove_tmp_with_error(
                tmp_dir, f"failed to rename {out_dir} to {old_dir}: {exc}", remove_all_fn
            )

    try:
        rename_fn(tmp_dir, out_dir)
    except OSError as exc:
        publish_err = f"failed to publish {out_dir}: {exc}"
        if has_old_out:
            try:
                rename_fn(old_dir, out_dir)
            except OSError as roll_err:
                return (
                    f"{publish_err}\n"
                    f"failed to restore backup {old_dir} to {out_dir} "
                    f"(tmp left at {tmp_dir}): {roll_err}"
                )
        return remove_tmp_with_error(tmp_dir, publish_err, remove_all_fn)

    if has_old_out:
        try:
            remove_all_fn(old_dir)
        except OSError as rm_err:
            if not is_enoent(rm_err):
                err_stream.write(f"warning: failed to remove {old_dir}: {rm_err}\n")

    return None


def go_quote(text: str) -> str:
    """Quote a string similarly to Go's %q for mismatch diagnostics."""
    return json.dumps(text, ensure_ascii=False)


def ensure_file_not_dir(path: Path, missing_prefix: str) -> None:
    """Ensure path exists and is not a directory."""
    try:
        st = os.stat(path)
    except OSError as exc:
        raise ValueError(f"{missing_prefix} {path}: {exc}") from exc
    if Path(path).is_dir() or (st.st_mode & 0o170000) == 0o040000:
        raise ValueError(f"failed to read {path}: path is a directory")
