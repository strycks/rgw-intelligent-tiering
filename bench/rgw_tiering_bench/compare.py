# SPDX-License-Identifier: LGPL-2.1-or-later
"""Compare two exported benchmark evidence directories for parity and summarize results."""

from __future__ import annotations

import csv
import os
import stat
import sys
import threading
from dataclasses import dataclass
from pathlib import Path
from typing import Any, TextIO

from .format_util import (
    RemoveAllFn,
    RenameFn,
    default_remove_all,
    go_json_dumps,
    go_quote,
    is_enoent,
    parse_json_lenient,
    publish_dir_swap,
    remove_tmp_with_error,
    validate_positive_int_field,
    validate_storage_classes,
    validate_target_storage_class,
    write_csv_row,
)

EXIT_OK = 0
EXIT_RUNTIME = 1
EXIT_USAGE = 2


@dataclass(slots=True)
class _ValidatedConfig:
    object_count: int = 0
    object_size: str = ""
    storage_classes: list[str] | None = None
    target_storage_class: str = ""
    list_interval_s: int = 0


@dataclass(slots=True)
class _ValidatedManifest:
    run_id: str = ""
    day_seconds: int = 0
    system: str = "unknown"
    day_seconds_source: str = "unknown"


def _optional_default_unknown(obj: dict[str, Any], key: str, path: str) -> str:
    val = obj.get(key)
    if val is None:
        return "unknown"
    if not isinstance(val, str):
        raise ValueError(f"failed to parse {path}: field {key} must be string")
    return val if val.strip() else "unknown"


def run_compare(
    evidence_dirs: list[str],
    out_dir: str,
    *,
    rename_fn: RenameFn = os.rename,
    remove_all_fn: RemoveAllFn = default_remove_all,
    stderr: TextIO | None = None,
    stop_event: threading.Event | None = None,
) -> tuple[int, str | None]:
    """Compare two evidence directories and atomically write compare.csv and compare.json.

    Returns (exit_code, error_message).
    """
    err_stream = stderr if stderr is not None else sys.stderr
    for ed in evidence_dirs:
        if os.path.lexists(Path(ed) / "collect.incomplete"):
            return EXIT_RUNTIME, f"incomplete collect in {ed}: collect.incomplete present"
    if len(evidence_dirs) != 2:
        return (
            EXIT_USAGE,
            f"exactly 2 --evidence directories are required, got {len(evidence_dirs)}",
        )
    if not out_dir.strip():
        return EXIT_USAGE, "--out directory is required"

    out_clean = os.path.normpath(out_dir)

    # Validate out_dir: must not exist, or must be an empty directory (exit 2).
    try:
        st_out = os.stat(out_clean)
    except OSError as exc:
        if not is_enoent(exc):
            return EXIT_USAGE, f"failed to stat --out directory {out_clean}: {exc}"
    else:
        if not stat.S_ISDIR(st_out.st_mode):
            return EXIT_USAGE, f"--out {out_clean} is not a directory"
        try:
            entries = os.listdir(out_clean)
        except OSError as exc:
            return EXIT_USAGE, f"failed to read --out directory {out_clean}: {exc}"
        if entries:
            return EXIT_USAGE, f"--out directory {out_clean} is not empty"

    # Check if graphs/settle_summary.csv exists in each evidence dir (exit 2 if ENOENT).
    for ed in evidence_dirs:
        summary_path = os.path.join(ed, "graphs", "settle_summary.csv")
        try:
            os.stat(summary_path)
        except OSError as exc:
            if is_enoent(exc):
                return EXIT_USAGE, f"missing {summary_path}: {exc}"

    val_cfgs = [_ValidatedConfig(), _ValidatedConfig()]
    val_manis = [_ValidatedManifest(), _ValidatedManifest()]
    summary_rows: list[list[list[str]]] = [[], []]
    violations: list[str] = []

    for idx, ed in enumerate(evidence_dirs):
        if stop_event is not None and stop_event.is_set():
            return EXIT_RUNTIME, "compare interrupted"
        # 1. Read & validate graphs/settle_summary.csv.
        summary_file = Path(ed) / "graphs" / "settle_summary.csv"
        try:
            with summary_file.open("r", encoding="utf-8", newline="") as f_sum:
                rows = list(csv.reader(f_sum))
        except OSError as exc:
            return EXIT_RUNTIME, f"failed to open {summary_file}: {exc}"
        except csv.Error as exc:
            return EXIT_RUNTIME, f"failed to parse {summary_file}: {exc}"
        if len(rows) < 2:
            violations.append(f"{summary_file}: must have header and at least 1 data row")
        else:
            expected_cols = len(rows[0])
            bad_row = False
            for row_idx, row in enumerate(rows[1:], start=2):
                if len(row) != expected_cols:
                    violations.append(
                        f"{summary_file}:{row_idx}: expected {expected_cols} fields, got {len(row)}"
                    )
                    bad_row = True
                    break
            if not bad_row:
                summary_rows[idx] = rows

        # 2. Read & validate config/bench.json.
        cfg_path = Path(ed) / "config" / "bench.json"
        try:
            cfg_obj = parse_json_lenient(cfg_path.read_bytes())
        except OSError as exc:
            return EXIT_RUNTIME, f"failed to read {cfg_path}: {exc}"
        except ValueError as exc:
            return EXIT_RUNTIME, f"failed to parse {cfg_path}: {exc}"
        if not isinstance(cfg_obj, dict):
            return EXIT_RUNTIME, f"failed to parse {cfg_path}: expected object"

        obj_count = validate_positive_int_field(cfg_obj, "object_count", str(cfg_path), violations)
        if obj_count is not None:
            val_cfgs[idx].object_count = obj_count

        obj_size = cfg_obj.get("object_size")
        if obj_size is None:
            violations.append(f"{cfg_path}: field object_size missing")
        elif not isinstance(obj_size, str):
            return EXIT_RUNTIME, f"failed to parse {cfg_path}: field object_size must be string"
        elif obj_size == "":
            violations.append(f"{cfg_path}: field object_size invalid: must not be empty")
        else:
            val_cfgs[idx].object_size = obj_size

        sc_list = validate_storage_classes(cfg_obj, str(cfg_path), violations)
        if sc_list is not None:
            val_cfgs[idx].storage_classes = sc_list

        raw_sc = cfg_obj.get("storage_classes")
        raw_sc_present = isinstance(raw_sc, list) and all(isinstance(x, str) for x in raw_sc)
        raw_sc_strings: list[str] = (
            list(raw_sc) if isinstance(raw_sc, list) and raw_sc_present else []
        )
        target_sc = validate_target_storage_class(
            cfg_obj, sc_list, raw_sc_present, raw_sc_strings, str(cfg_path), violations
        )
        if target_sc is not None:
            val_cfgs[idx].target_storage_class = target_sc

        list_interval = validate_positive_int_field(
            cfg_obj, "list_interval_s", str(cfg_path), violations
        )
        if list_interval is not None:
            val_cfgs[idx].list_interval_s = list_interval

        # 3. Read & validate manifest.json.
        m_path = Path(ed) / "manifest.json"
        try:
            m_obj = parse_json_lenient(m_path.read_bytes())
        except OSError as exc:
            return EXIT_RUNTIME, f"failed to read {m_path}: {exc}"
        except ValueError as exc:
            return EXIT_RUNTIME, f"failed to parse {m_path}: {exc}"
        if not isinstance(m_obj, dict):
            return EXIT_RUNTIME, f"failed to parse {m_path}: expected object"

        run_id = m_obj.get("run_id")
        if run_id is None:
            violations.append(f"{m_path}: field run_id missing")
        elif not isinstance(run_id, str):
            return EXIT_RUNTIME, f"failed to parse {m_path}: field run_id must be string"
        elif not run_id.strip():
            violations.append(f"{m_path}: field run_id invalid: must not be empty")
        else:
            val_manis[idx].run_id = run_id

        day_s = validate_positive_int_field(m_obj, "day_seconds", str(m_path), violations)
        if day_s is not None:
            val_manis[idx].day_seconds = day_s

        try:
            val_manis[idx].system = _optional_default_unknown(m_obj, "system", str(m_path))
            val_manis[idx].day_seconds_source = _optional_default_unknown(
                m_obj, "day_seconds_source", str(m_path)
            )
        except ValueError as exc:
            return EXIT_RUNTIME, str(exc)

    if violations:
        msg = "\n".join(violations)
        err_stream.write(f"{msg}\n")
        return EXIT_RUNTIME, msg

    # Verify checked fields match between run A and run B.
    mismatches: list[str] = []
    if val_cfgs[0].object_count != val_cfgs[1].object_count:
        mismatches.append(
            f"object_count: run A={val_cfgs[0].object_count}, run B={val_cfgs[1].object_count}"
        )
    if val_cfgs[0].object_size != val_cfgs[1].object_size:
        mismatches.append(
            f"object_size: run A={go_quote(val_cfgs[0].object_size)}, "
            f"run B={go_quote(val_cfgs[1].object_size)}"
        )
    if val_cfgs[0].storage_classes != val_cfgs[1].storage_classes:
        sc_a = " ".join(val_cfgs[0].storage_classes or [])
        sc_b = " ".join(val_cfgs[1].storage_classes or [])
        mismatches.append(f"storage_classes: run A=[{sc_a}], run B=[{sc_b}]")
    if val_cfgs[0].target_storage_class != val_cfgs[1].target_storage_class:
        mismatches.append(
            f"target_storage_class: run A={go_quote(val_cfgs[0].target_storage_class)}, "
            f"run B={go_quote(val_cfgs[1].target_storage_class)}"
        )
    if val_cfgs[0].list_interval_s != val_cfgs[1].list_interval_s:
        mismatches.append(
            f"list_interval_s: run A={val_cfgs[0].list_interval_s}, "
            f"run B={val_cfgs[1].list_interval_s}"
        )
    if val_manis[0].day_seconds != val_manis[1].day_seconds:
        mismatches.append(
            f"day_seconds: run A={val_manis[0].day_seconds}, run B={val_manis[1].day_seconds}"
        )

    if mismatches:
        msg = "\n".join(mismatches)
        err_stream.write(f"{msg}\n")
        return EXIT_RUNTIME, msg

    # Atomic publish using directory swap.
    parent_dir = os.path.dirname(out_clean) or "."
    base_name = os.path.basename(out_clean)
    try:
        os.makedirs(parent_dir, exist_ok=True)
    except OSError as exc:
        return EXIT_RUNTIME, f"failed to create directory {parent_dir}: {exc}"

    tmp_dir = os.path.join(parent_dir, f"{base_name}.tmp-{os.getpid()}")
    try:
        remove_all_fn(tmp_dir)
    except OSError as exc:
        if not is_enoent(exc):
            return EXIT_RUNTIME, f"failed to clear tmp directory {tmp_dir}: {exc}"
    try:
        os.mkdir(tmp_dir, 0o755)
    except OSError as exc:
        return EXIT_RUNTIME, f"failed to create temp directory {tmp_dir}: {exc}"

    try:
        compare_csv = Path(tmp_dir) / "compare.csv"
        with compare_csv.open("w", encoding="utf-8", newline="") as f_csv:
            write_csv_row(f_csv, summary_rows[0][0])
            for row in summary_rows[0][1:]:
                write_csv_row(f_csv, row)
            for row in summary_rows[1][1:]:
                write_csv_row(f_csv, row)

        comp_out = {
            "runs": [
                {
                    "evidence": evidence_dirs[0],
                    "run_id": val_manis[0].run_id,
                    "system": val_manis[0].system,
                    "day_seconds": val_manis[0].day_seconds,
                    "day_seconds_source": val_manis[0].day_seconds_source,
                },
                {
                    "evidence": evidence_dirs[1],
                    "run_id": val_manis[1].run_id,
                    "system": val_manis[1].system,
                    "day_seconds": val_manis[1].day_seconds,
                    "day_seconds_source": val_manis[1].day_seconds_source,
                },
            ],
            "checked_fields": {
                "object_count": val_cfgs[0].object_count,
                "object_size": val_cfgs[0].object_size,
                "storage_classes": val_cfgs[0].storage_classes,
                "target_storage_class": val_cfgs[0].target_storage_class,
                "list_interval_s": val_cfgs[0].list_interval_s,
                "day_seconds": val_manis[0].day_seconds,
            },
        }
        compare_json = Path(tmp_dir) / "compare.json"
        compare_json.write_bytes((go_json_dumps(comp_out, indent=2) + "\n").encode("utf-8"))
    except Exception as exc:
        return EXIT_RUNTIME, remove_tmp_with_error(tmp_dir, str(exc), remove_all_fn)

    if stop_event is not None and stop_event.is_set():
        return EXIT_RUNTIME, remove_tmp_with_error(tmp_dir, "compare interrupted", remove_all_fn)

    swap_err = publish_dir_swap(
        tmp_dir,
        out_clean,
        rename_fn=rename_fn,
        remove_all_fn=remove_all_fn,
        stderr=err_stream,
    )
    if swap_err is not None:
        return EXIT_RUNTIME, swap_err
    return EXIT_OK, None
