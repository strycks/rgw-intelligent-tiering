# SPDX-License-Identifier: LGPL-2.1-or-later
"""Export benchmark evidence directories into Go-identical CSV files and SCHEMA.md."""

from __future__ import annotations

import importlib.resources
import json
import os
import stat
import sys
import threading
from collections.abc import Callable
from dataclasses import dataclass
from pathlib import Path
from typing import Any, TextIO

from .format_util import (
    RemoveAllFn,
    RenameFn,
    default_remove_all,
    duration_seconds,
    ensure_file_not_dir,
    format_flatten_number,
    format_float3,
    format_rfc3339_ns,
    format_t_s,
    go_json_dumps,
    is_enoent,
    parse_epoch_float_ns,
    parse_json_lenient,
    parse_rfc3339_ns,
    publish_dir_swap,
    remove_tmp_with_error,
    validate_positive_int_field,
    validate_storage_classes,
    validate_target_storage_class,
    write_csv_row,
)
from .logparse import parse_reader

_SETTLE_SUMMARY_HEADER = [
    "run_id",
    "system",
    "n_observed",
    "list_interval_s",
    "storage_class",
    "first_lo_s",
    "first_hi_s",
    "all_lo_s",
    "all_hi_s",
    "ramp_min_s",
    "ramp_max_s",
    "rate_min_obj_s",
    "rate_max_obj_s",
    "settle_status",
]

_SCHEMA_MD_HEADER = (
    "# Export Data Schema (rgw-tiering-bench export)\n\n"
    "This document describes all CSV files exported under `graphs/`.\n\n"
    "| File | Columns | Source |\n"
    "|---|---|---|\n"
    "| `phases.csv` | `ts,t_s,phase,event,status,name` | `phases.jsonl` |\n"
    "| `listing.csv` | `ts_start,ts_end,t_s,phase,storage_class,count` | "
    "`warp/put/listing.json`, `wait/*/listing.jsonl` |\n"
    "| `prom/<query_id>.csv` | `ts,t_s,series,value` | `prometheus/<query_id>.json` |\n"
    "| `prom/_status.csv` | `query_id,status,reason` | `prometheus/status.json` |\n"
    "| `components/<component>__<host>__<event>.csv` | `ts,t_s,<flattened_keys...>` | "
    "`logs/*/*.stdout.log` |\n"
    "| `settle_summary.csv` | "
    "`run_id,system,n_observed,list_interval_s,storage_class,"
    "first_lo_s,first_hi_s,all_lo_s,all_hi_s,"
    "ramp_min_s,ramp_max_s,rate_min_obj_s,rate_max_obj_s,settle_status` | "
    "`wait/settle/listing.jsonl`, `manifest.json`, `config/bench.json`, `phases.jsonl` |\n"
    "| `unparsable.csv` | `file,line_no` | Unparsable lines from stdout logs |\n"
    "| `SCHEMA.md` | Self-describing schema documentation | Auto-generated |\n\n"
    "### settle_summary.csv Definitions\n"
    "- `t0`: ts of the last end event of the put phase with status OK "
    "(all times are in seconds from t0, 3 decimal places, rounded half-away-from-zero).\n"
    "- `reached_k(s)`: for class C with index k ≥ 1 in storage_classes, "
    "reached_k(s) = Σ count(s, c) over all c with index ≥ k.\n"
    "- `first`: the first sample with reached_k > 0.\n"
    "- `all`: the first sample with reached_k = n_observed.\n"
    "- With event sample s_i: `hi = ts_end(s_i) - t0`; "
    "`lo = ts_start(s_{i-1}) - t0` if i > 1, otherwise `lo = 0`.\n"
    "- `ramp_min = max(0, all_lo - first_hi)`, `ramp_max = all_hi - first_lo`.\n"
    "- `rate_min = n_observed / ramp_max`; `rate_max = n_observed / ramp_min` "
    "(left empty if ramp_min = 0). Unit objects/s, 3 decimal places.\n"
    "- `settle_status`: status of the last end event of the settle phase "
    "(SETTLED, TIMEOUT, ..., or NO_END).\n"
)


class ExportError(RuntimeError):
    """Raised when evidence validation or export fails."""


@dataclass(slots=True)
class PhaseRecord:
    phase: str
    event: str
    ts_ns: int
    status: str = ""
    name: str = ""


@dataclass(slots=True)
class ListingEntry:
    ts_start_ns: int
    ts_end_ns: int
    classes: dict[str, int]


@dataclass(slots=True)
class PromQuery:
    id: str
    expr: str
    unit: str
    description: str
    metrics: list[str]


CalcTsFn = Callable[[int], tuple[str, str]]


def load_queries() -> list[PromQuery]:
    """Load the embedded Prometheus query registry."""
    raw = importlib.resources.files("rgw_tiering_bench").joinpath("queries.json").read_bytes()
    data = json.loads(raw.decode("utf-8"))
    queries: list[PromQuery] = []
    for item in data:
        queries.append(
            PromQuery(
                id=str(item["id"]),
                expr=str(item["expr"]),
                unit=str(item["unit"]),
                description=str(item["description"]),
                metrics=[str(m) for m in item.get("metrics", [])],
            )
        )
    return queries


def flatten_map(prefix: str, mapping: dict[str, Any], dest: dict[str, str]) -> None:
    """Flatten a nested JSON object to dot-separated keys matching Go's flattenMap."""
    for key, val in mapping.items():
        full_key = f"{prefix}.{key}" if prefix else key
        if isinstance(val, dict):
            flatten_map(full_key, val, dest)
        elif isinstance(val, list):
            try:
                dest[full_key] = go_json_dumps(val, indent=None, sort_keys=True)
            except (TypeError, ValueError):
                dest[full_key] = ""
        elif val is None:
            dest[full_key] = ""
        elif isinstance(val, str):
            dest[full_key] = val
        elif isinstance(val, bool):
            dest[full_key] = "true" if val else "false"
        elif isinstance(val, (int, float)):
            dest[full_key] = format_flatten_number(val)
        else:
            dest[full_key] = str(val)


def _as_optional_str(obj: dict[str, Any], key: str, path: str) -> str:
    val = obj.get(key)
    if val is None:
        return ""
    if not isinstance(val, str):
        raise ExportError(f"{path}: field {key} must be string")
    return val


_GO_ZERO_TIME_NS = parse_rfc3339_ns("0001-01-01T00:00:00Z")


def _raise_export_walk_error(exc: OSError) -> None:
    raise ExportError(f"failed to list logs directory: {exc}") from exc


def _parse_listing_obj(raw_obj: Any, source: str) -> ListingEntry:
    if not isinstance(raw_obj, dict):
        raise ExportError(f"corrupt json in {source}: expected object")
    ts_start_raw = raw_obj.get("ts_start")
    ts_end_raw = raw_obj.get("ts_end")
    ts_start_ns = _GO_ZERO_TIME_NS if ts_start_raw is None else parse_rfc3339_ns(str(ts_start_raw))
    ts_end_ns = _GO_ZERO_TIME_NS if ts_end_raw is None else parse_rfc3339_ns(str(ts_end_raw))
    classes_raw = raw_obj.get("classes")
    classes: dict[str, int] = {}
    if classes_raw is not None:
        if not isinstance(classes_raw, dict):
            raise ExportError(f"corrupt json in {source}: classes must be object")
        for k, v in classes_raw.items():
            if type(v) is not int:
                raise ExportError(f"corrupt json in {source}: class count must be integer")
            classes[str(k)] = v
    return ListingEntry(ts_start_ns=ts_start_ns, ts_end_ns=ts_end_ns, classes=classes)


def _read_phase_records(path: Path) -> list[PhaseRecord]:
    records: list[PhaseRecord] = []
    try:
        with path.open("r", encoding="utf-8", errors="replace") as f:
            for line_num, line in enumerate(f, start=1):
                if not line.strip():
                    continue
                try:
                    raw = parse_json_lenient(line)
                    if not isinstance(raw, dict):
                        raise ValueError("expected JSON object")
                    ts_val = raw.get("ts")
                    ts_ns = _GO_ZERO_TIME_NS if ts_val is None else parse_rfc3339_ns(str(ts_val))
                    rec = PhaseRecord(
                        phase=_as_optional_str(raw, "phase", f"{path}:{line_num}"),
                        event=_as_optional_str(raw, "event", f"{path}:{line_num}"),
                        ts_ns=ts_ns,
                        status=_as_optional_str(raw, "status", f"{path}:{line_num}"),
                        name=_as_optional_str(raw, "name", f"{path}:{line_num}"),
                    )
                except (ValueError, ExportError) as exc:
                    raise ExportError(f"corrupt line in {path}:{line_num}: {exc}") from exc
                records.append(rec)
    except OSError as exc:
        raise ExportError(f"error reading {path}: {exc}") from exc
    return records


def _export_phases(out_dir: Path, records: list[PhaseRecord], calc_ts: CalcTsFn) -> None:
    with (out_dir / "phases.csv").open("w", encoding="utf-8", newline="") as f:
        write_csv_row(f, ["ts", "t_s", "phase", "event", "status", "name"])
        for rec in records:
            ts_str, t_s_str = calc_ts(rec.ts_ns)
            write_csv_row(f, [ts_str, t_s_str, rec.phase, rec.event, rec.status, rec.name])


def _export_listing(
    evidence_dir: Path,
    out_dir: Path,
    configured_classes: list[str],
    calc_ts: CalcTsFn,
) -> tuple[bool, bool, bool]:
    missing_warp_put = False
    missing_settle = False
    missing_resettle = False

    with (out_dir / "listing.csv").open("w", encoding="utf-8", newline="") as f_out:
        write_csv_row(f_out, ["ts_start", "ts_end", "t_s", "phase", "storage_class", "count"])

        def write_sample(phase: str, entry: ListingEntry) -> None:
            ts_start_str, t_s_str = calc_ts(entry.ts_start_ns)
            ts_end_str = format_rfc3339_ns(entry.ts_end_ns)
            all_classes = sorted(set(configured_classes) | set(entry.classes.keys()))
            for sc in all_classes:
                write_csv_row(
                    f_out,
                    [ts_start_str, ts_end_str, t_s_str, phase, sc, str(entry.classes.get(sc, 0))],
                )

        # 1. warp/put/listing.json
        put_path = evidence_dir / "warp" / "put" / "listing.json"
        try:
            st = os.stat(put_path)
        except OSError as exc:
            if is_enoent(exc):
                missing_warp_put = True
            else:
                raise ExportError(f"failed to stat {put_path}: {exc}") from exc
        else:
            if stat.S_ISDIR(st.st_mode):
                raise ExportError(f"failed to read {put_path}: path is a directory")
            try:
                raw_obj = parse_json_lenient(put_path.read_bytes())
                entry = _parse_listing_obj(raw_obj, str(put_path))
            except OSError as exc:
                raise ExportError(f"failed to read {put_path}: {exc}") from exc
            except ValueError as exc:
                raise ExportError(f"corrupt json in {put_path}: {exc}") from exc
            write_sample("put", entry)

        # 2. wait/settle/listing.jsonl and 3. wait/resettle/listing.jsonl
        for phase_name, rel_parts in (
            ("settle", ("wait", "settle", "listing.jsonl")),
            ("resettle", ("wait", "resettle", "listing.jsonl")),
        ):
            path = evidence_dir.joinpath(*rel_parts)
            try:
                st = os.stat(path)
            except OSError as exc:
                if is_enoent(exc):
                    if phase_name == "settle":
                        missing_settle = True
                    else:
                        missing_resettle = True
                    continue
                raise ExportError(f"failed to stat {path}: {exc}") from exc
            if stat.S_ISDIR(st.st_mode):
                raise ExportError(f"failed to read {path}: path is a directory")
            try:
                with path.open("r", encoding="utf-8", errors="replace") as f_in:
                    for line_num, line in enumerate(f_in, start=1):
                        if not line.strip():
                            continue
                        try:
                            raw_obj = parse_json_lenient(line)
                            entry = _parse_listing_obj(raw_obj, f"{path}:{line_num}")
                        except (ValueError, ExportError) as exc:
                            raise ExportError(f"corrupt line in {path}:{line_num}: {exc}") from exc
                        write_sample(phase_name, entry)
            except OSError as exc:
                raise ExportError(f"error reading {path}: {exc}") from exc

    return missing_warp_put, missing_settle, missing_resettle


def _export_prom(evidence_dir: Path, out_dir: Path, calc_ts: CalcTsFn) -> tuple[bool, bool]:
    prom_in_dir = evidence_dir / "prometheus"
    try:
        st = os.stat(prom_in_dir)
    except OSError as exc:
        if is_enoent(exc):
            return True, False
        raise ExportError(f"failed to stat {prom_in_dir}: {exc}") from exc
    if not stat.S_ISDIR(st.st_mode):
        raise ExportError(f"{prom_in_dir} is not a directory")

    prom_out_dir = out_dir / "prom"
    prom_out_dir.mkdir(parents=True, exist_ok=True)

    missing_prom_status = False
    status_path = prom_in_dir / "status.json"
    try:
        st_status = os.stat(status_path)
    except OSError as exc:
        if is_enoent(exc):
            missing_prom_status = True
        else:
            raise ExportError(f"failed to stat {status_path}: {exc}") from exc
    else:
        if stat.S_ISDIR(st_status.st_mode):
            raise ExportError(f"failed to read {status_path}: path is a directory")
        try:
            raw_statuses = parse_json_lenient(status_path.read_bytes())
        except OSError as exc:
            raise ExportError(f"failed to read {status_path}: {exc}") from exc
        except ValueError as exc:
            raise ExportError(f"corrupt json in {status_path}: {exc}") from exc
        if not isinstance(raw_statuses, list):
            raise ExportError(f"corrupt json in {status_path}: expected array")
        statuses: list[tuple[str, str, str]] = []
        for item in raw_statuses:
            if not isinstance(item, dict):
                raise ExportError(f"corrupt json in {status_path}: expected object element")
            statuses.append(
                (
                    _as_optional_str(item, "id", str(status_path)),
                    _as_optional_str(item, "status", str(status_path)),
                    _as_optional_str(item, "reason", str(status_path)),
                )
            )
        statuses.sort(key=lambda s: s[0])
        with (prom_out_dir / "_status.csv").open("w", encoding="utf-8", newline="") as f_st:
            write_csv_row(f_st, ["query_id", "status", "reason"])
            for qid, qstatus, qreason in statuses:
                write_csv_row(f_st, [qid, qstatus, qreason])

    queries = sorted(load_queries(), key=lambda q: q.id)
    for query in queries:
        q_path = prom_in_dir / f"{query.id}.json"
        try:
            st_q = os.stat(q_path)
        except OSError as exc:
            if is_enoent(exc):
                continue
            raise ExportError(f"failed to stat {q_path}: {exc}") from exc
        if stat.S_ISDIR(st_q.st_mode):
            raise ExportError(f"failed to read {q_path}: path is a directory")
        try:
            resp = parse_json_lenient(q_path.read_bytes())
        except OSError as exc:
            raise ExportError(f"failed to read {q_path}: {exc}") from exc
        except ValueError as exc:
            raise ExportError(f"corrupt prometheus json in {q_path}: {exc}") from exc
        if not isinstance(resp, dict):
            raise ExportError(f"corrupt prometheus json in {q_path}: expected object")
        if resp.get("status") == "SKIPPED":
            continue

        rows: list[tuple[int, str, str, str, str]] = []
        data_obj = resp.get("data")
        results = data_obj.get("result") if isinstance(data_obj, dict) else None
        if isinstance(results, list):
            for res in results:
                if not isinstance(res, dict):
                    continue
                metric = res.get("metric")
                label_pairs: list[str] = []
                if isinstance(metric, dict):
                    for k, v in metric.items():
                        if k == "__name__":
                            continue
                        label_pairs.append(f"{k}={v}")
                label_pairs.sort()
                series = ",".join(label_pairs)

                values = res.get("values")
                if not isinstance(values, list):
                    continue
                for v_pair in values:
                    if not isinstance(v_pair, list) or len(v_pair) < 2:
                        continue
                    epoch_raw = v_pair[0]
                    val_str = v_pair[1]
                    if isinstance(epoch_raw, bool) or not isinstance(epoch_raw, (int, float)):
                        continue
                    if not isinstance(val_str, str):
                        continue
                    t_ns = parse_epoch_float_ns(float(epoch_raw))
                    ts_str, t_s_str = calc_ts(t_ns)
                    rows.append((t_ns, series, ts_str, t_s_str, val_str))

        rows.sort(key=lambda r: (r[0], r[1]))
        with (prom_out_dir / f"{query.id}.csv").open("w", encoding="utf-8", newline="") as f_out:
            write_csv_row(f_out, ["ts", "t_s", "series", "value"])
            for _, series, ts_str, t_s_str, val_str in rows:
                write_csv_row(f_out, [ts_str, t_s_str, series, val_str])

    return False, missing_prom_status


def _export_components(evidence_dir: Path, out_dir: Path, calc_ts: CalcTsFn) -> None:
    logs_dir = evidence_dir / "logs"
    log_files: list[Path] = []
    for root, dirs, files in os.walk(logs_dir, onerror=_raise_export_walk_error):
        dirs.sort()
        for name in files:
            if name.endswith(".stdout.log"):
                log_files.append(Path(root) / name)
    log_files.sort(key=str)

    event_groups: dict[tuple[str, str, str], list[tuple[int, dict[str, str]]]] = {}
    keys_per_group: dict[tuple[str, str, str], set[str]] = {}
    all_unparsable: list[tuple[str, int]] = []

    for path in log_files:
        rel_path = os.path.relpath(path, evidence_dir)
        host = path.parent.name
        file_name = path.name
        if "ingress" in file_name:
            comp = "ingress"
        elif "transitiond" in file_name:
            comp = "transitiond"
        else:
            comp = "agent"

        with path.open("rb") as f_log:
            try:
                res = parse_reader(f_log, comp)
            except ValueError as exc:
                raise ExportError(f"error reading {path}: {exc}") from exc

        for up in res.unparsable:
            all_unparsable.append((rel_path, up.line_num))

        for entry in res.entries:
            key = (comp, host, entry.event)
            flattened: dict[str, str] = {}
            flatten_map("", entry.payload, flattened)
            ts_ns = parse_rfc3339_ns(entry.timestamp_str)
            event_groups.setdefault(key, []).append((ts_ns, flattened))
            keys_per_group.setdefault(key, set()).update(flattened.keys())

    all_unparsable.sort(key=lambda item: (item[0], item[1]))
    with (out_dir / "unparsable.csv").open("w", encoding="utf-8", newline="") as f_unp:
        write_csv_row(f_unp, ["file", "line_no"])
        for rel_file, line_no in all_unparsable:
            write_csv_row(f_unp, [rel_file, str(line_no)])

    sorted_keys = sorted(event_groups.keys())
    if not sorted_keys:
        return

    comp_out_dir = out_dir / "components"
    comp_out_dir.mkdir(parents=True, exist_ok=True)
    for key in sorted_keys:
        comp, host, event = key
        col_names = sorted(keys_per_group[key])
        records = sorted(event_groups[key], key=lambda rec: rec[0])
        csv_path = comp_out_dir / f"{comp}__{host}__{event}.csv"
        with csv_path.open("w", encoding="utf-8", newline="") as f_out:
            write_csv_row(f_out, ["ts", "t_s", *col_names])
            for ts_ns, payload in records:
                ts_str, t_s_str = calc_ts(ts_ns)
                row = [ts_str, t_s_str] + [payload.get(col, "") for col in col_names]
                write_csv_row(f_out, row)


def export_settle_summary(
    evidence_dir: str | Path,
    out_dir: str | Path,
    phase_records: list[PhaseRecord],
    storage_classes: list[str],
    list_interval_s: int,
) -> bool:
    """Write settle_summary.csv into out_dir; return True if settle listing is missing."""
    ev_dir = Path(evidence_dir)
    target_out = Path(out_dir)
    listing_path = ev_dir / "wait" / "settle" / "listing.jsonl"
    try:
        st = os.stat(listing_path)
    except OSError as exc:
        if is_enoent(exc):
            return True
        raise ExportError(f"failed to stat {listing_path}: {exc}") from exc
    if stat.S_ISDIR(st.st_mode):
        raise ExportError(f"{listing_path} is a directory")

    manifest_path = ev_dir / "manifest.json"
    try:
        manifest = parse_json_lenient(manifest_path.read_bytes())
    except OSError as exc:
        raise ExportError(f"failed to read {manifest_path}: {exc}") from exc
    except ValueError as exc:
        raise ExportError(f"failed to parse {manifest_path}: {exc}") from exc
    if not isinstance(manifest, dict):
        raise ExportError(f"failed to parse {manifest_path}: expected object")

    run_id = _as_optional_str(manifest, "run_id", str(manifest_path))
    system = _as_optional_str(manifest, "system", str(manifest_path))
    if not system.strip():
        system = "unknown"
    n_obs_raw = manifest.get("n_observed")
    if type(n_obs_raw) is not int or n_obs_raw <= 0:
        raise ExportError(f"missing or invalid n_observed in {manifest_path}")
    n_observed = n_obs_raw

    t0_ns: int | None = None
    for pr in phase_records:
        if pr.phase == "put" and pr.event == "end" and pr.status.lower() == "ok":
            t0_ns = None if pr.ts_ns == _GO_ZERO_TIME_NS else pr.ts_ns
    if t0_ns is None:
        raise ExportError("missing OK end event for phase 'put' in phases.jsonl")

    settle_start_ns: int | None = None
    for pr in phase_records:
        if pr.phase == "settle" and pr.event == "start":
            settle_start_ns = pr.ts_ns

    settle_status = "NO_END"
    for pr in phase_records:
        if pr.phase == "settle" and pr.event == "end":
            if settle_start_ns is not None and pr.ts_ns < settle_start_ns:
                continue
            settle_status = pr.status

    sc_set = set(storage_classes)
    samples: list[ListingEntry] = []
    try:
        with listing_path.open("r", encoding="utf-8", errors="replace") as f_in:
            for line in f_in:
                stripped = line.strip()
                if not stripped:
                    continue
                try:
                    raw_obj = parse_json_lenient(stripped)
                    entry = _parse_listing_obj(raw_obj, str(listing_path))
                except (ValueError, ExportError) as exc:
                    raise ExportError(f"invalid json in {listing_path}: {exc}") from exc
                if settle_start_ns is not None and entry.ts_start_ns < settle_start_ns:
                    continue
                for sc in entry.classes:
                    if sc not in sc_set:
                        raise ExportError(
                            f"storage class {sc!r} in {listing_path} "
                            f"not in storage_classes {storage_classes}"
                        )
                samples.append(entry)
    except OSError as exc:
        raise ExportError(f"error reading {listing_path}: {exc}") from exc

    with (target_out / "settle_summary.csv").open("w", encoding="utf-8", newline="") as f_out:
        write_csv_row(f_out, _SETTLE_SUMMARY_HEADER)
        for k in range(1, len(storage_classes)):
            sc = storage_classes[k]
            higher = storage_classes[k:]

            first_idx = -1
            all_idx = -1
            for i, sample in enumerate(samples):
                reached = sum(sample.classes.get(c, 0) for c in higher)
                if first_idx == -1 and reached > 0:
                    first_idx = i
                if all_idx == -1 and reached == n_observed:
                    all_idx = i

            first_lo_str = first_hi_str = ""
            all_lo_str = all_hi_str = ""
            ramp_min_str = ramp_max_str = ""
            rate_min_str = rate_max_str = ""
            first_lo = first_hi = all_lo = all_hi = 0.0

            if first_idx != -1:
                first_hi = duration_seconds(samples[first_idx].ts_end_ns - t0_ns)
                first_lo = (
                    duration_seconds(samples[first_idx - 1].ts_start_ns - t0_ns)
                    if first_idx > 0
                    else 0.0
                )
                first_lo_str = format_float3(first_lo)
                first_hi_str = format_float3(first_hi)

            if all_idx != -1:
                all_hi = duration_seconds(samples[all_idx].ts_end_ns - t0_ns)
                all_lo = (
                    duration_seconds(samples[all_idx - 1].ts_start_ns - t0_ns)
                    if all_idx > 0
                    else 0.0
                )
                all_lo_str = format_float3(all_lo)
                all_hi_str = format_float3(all_hi)

            if first_idx != -1 and all_idx != -1:
                ramp_min = max(0.0, all_lo - first_hi)
                ramp_max = all_hi - first_lo
                ramp_min_str = format_float3(ramp_min)
                ramp_max_str = format_float3(ramp_max)
                if ramp_max > 0.0:
                    rate_min_str = format_float3(float(n_observed) / ramp_max)
                if ramp_min > 0.0:
                    rate_max_str = format_float3(float(n_observed) / ramp_min)

            write_csv_row(
                f_out,
                [
                    run_id,
                    system,
                    str(n_observed),
                    str(list_interval_s),
                    sc,
                    first_lo_str,
                    first_hi_str,
                    all_lo_str,
                    all_hi_str,
                    ramp_min_str,
                    ramp_max_str,
                    rate_min_str,
                    rate_max_str,
                    settle_status,
                ],
            )
    return False


def _generate_schema_md(
    out_dir: Path,
    missing_warp_put: bool,
    missing_settle: bool,
    missing_resettle: bool,
    missing_prom: bool,
    missing_prom_status: bool,
) -> None:
    parts = [_SCHEMA_MD_HEADER]
    if missing_warp_put:
        parts.append("\nMISSING: warp/put/listing.json\n")
    if missing_settle:
        parts.append("\nMISSING: wait/settle/listing.jsonl\n")
    if missing_resettle:
        parts.append("\nMISSING: wait/resettle/listing.jsonl\n")
    if missing_prom:
        parts.append("\nMISSING: prometheus/\n")
    elif missing_prom_status:
        parts.append("\nMISSING: prometheus/status.json\n")
    (out_dir / "SCHEMA.md").write_text("".join(parts), encoding="utf-8")


def _check_stopped(stop_event: threading.Event | None) -> None:
    if stop_event is not None and stop_event.is_set():
        raise ExportError("export interrupted")


def export_run(
    evidence_dir: str | Path,
    out_dir: str | Path = "",
    *,
    rename_fn: RenameFn = os.rename,
    remove_all_fn: RemoveAllFn = default_remove_all,
    stderr: TextIO | None = None,
    stop_event: threading.Event | None = None,
) -> None:
    """Process evidence_dir and atomically publish exported CSVs and SCHEMA.md to out_dir."""
    err_stream = stderr if stderr is not None else sys.stderr
    ev_dir = Path(evidence_dir)
    out_clean = os.path.normpath(str(out_dir) if str(out_dir) else str(ev_dir / "graphs"))

    # A collect.incomplete marker means collect started and did not finish; refuse before any check.
    if os.path.lexists(ev_dir / "collect.incomplete"):
        raise ExportError(f"incomplete collect in {ev_dir}: collect.incomplete present")
    _check_stopped(stop_event)

    # 1. Mandatory upfront checks before creating any temp directory.
    phases_path = ev_dir / "phases.jsonl"
    cfg_path = ev_dir / "config" / "bench.json"
    manifest_path = ev_dir / "manifest.json"
    logs_dir = ev_dir / "logs"
    try:
        ensure_file_not_dir(phases_path, "missing")
        ensure_file_not_dir(cfg_path, "missing")
        ensure_file_not_dir(manifest_path, "missing")
        st_logs = os.stat(logs_dir)
    except (ValueError, OSError) as exc:
        if isinstance(exc, OSError):
            raise ExportError(f"missing logs directory in {ev_dir}: {exc}") from exc
        raise ExportError(str(exc)) from exc
    if not stat.S_ISDIR(st_logs.st_mode):
        raise ExportError(f"{logs_dir} is not a directory")

    try:
        cfg_obj = parse_json_lenient(cfg_path.read_bytes())
    except OSError as exc:
        raise ExportError(f"failed to read {cfg_path}: {exc}") from exc
    except ValueError as exc:
        raise ExportError(f"failed to parse {cfg_path}: {exc}") from exc
    if not isinstance(cfg_obj, dict):
        raise ExportError(f"failed to parse {cfg_path}: expected object")

    try:
        manifest_obj = parse_json_lenient(manifest_path.read_bytes())
    except OSError as exc:
        raise ExportError(f"failed to read {manifest_path}: {exc}") from exc
    except ValueError as exc:
        raise ExportError(f"failed to parse {manifest_path}: {exc}") from exc
    if not isinstance(manifest_obj, dict):
        raise ExportError(f"failed to parse {manifest_path}: expected object")

    violations: list[str] = []
    sc_list = validate_storage_classes(cfg_obj, str(cfg_path), violations)
    raw_sc = cfg_obj.get("storage_classes")
    raw_sc_present = isinstance(raw_sc, list) and all(isinstance(x, str) for x in raw_sc)
    raw_sc_strings: list[str] = list(raw_sc) if isinstance(raw_sc, list) and raw_sc_present else []
    validate_target_storage_class(
        cfg_obj, sc_list, raw_sc_present, raw_sc_strings, str(cfg_path), violations
    )
    list_interval_s = validate_positive_int_field(
        cfg_obj, "list_interval_s", str(cfg_path), violations
    )

    run_id_val = manifest_obj.get("run_id")
    if run_id_val is None:
        violations.append(f"{manifest_path}: field run_id missing")
    elif not isinstance(run_id_val, str) or not run_id_val.strip():
        violations.append(f"{manifest_path}: field run_id invalid: must not be empty")
    validate_positive_int_field(manifest_obj, "n_observed", str(manifest_path), violations)

    if violations:
        msg = "\n".join(violations)
        err_stream.write(f"{msg}\n")
        raise ExportError(msg)

    assert sc_list is not None
    assert list_interval_s is not None

    # 2. Read phases.jsonl and find last start of phase "put".
    phase_records = _read_phase_records(phases_path)
    put_start_ns: int | None = None
    for pr in phase_records:
        if pr.phase == "put" and pr.event == "start":
            put_start_ns = None if pr.ts_ns == _GO_ZERO_TIME_NS else pr.ts_ns
    if put_start_ns is None:
        raise ExportError(f"missing start event for phase 'put' in {phases_path}")

    def calc_ts(t_ns: int) -> tuple[str, str]:
        return format_rfc3339_ns(t_ns), format_t_s(duration_seconds(t_ns - put_start_ns))

    parent_dir = os.path.dirname(out_clean) or "."
    base_name = os.path.basename(out_clean)
    try:
        os.makedirs(parent_dir, exist_ok=True)
    except OSError as exc:
        raise ExportError(f"failed to create directory {parent_dir}: {exc}") from exc

    tmp_dir = os.path.join(parent_dir, f"{base_name}.tmp-{os.getpid()}")
    try:
        remove_all_fn(tmp_dir)
    except OSError as exc:
        if not is_enoent(exc):
            raise ExportError(f"failed to clear tmp directory {tmp_dir}: {exc}") from exc
    try:
        os.mkdir(tmp_dir, 0o755)
    except OSError as exc:
        raise ExportError(f"failed to create temp directory {tmp_dir}: {exc}") from exc

    tmp_path = Path(tmp_dir)
    try:
        _export_phases(tmp_path, phase_records, calc_ts)
        _check_stopped(stop_event)
        missing_warp_put, missing_settle, missing_resettle = _export_listing(
            ev_dir, tmp_path, sc_list, calc_ts
        )
        _check_stopped(stop_event)
        missing_prom, missing_prom_status = _export_prom(ev_dir, tmp_path, calc_ts)
        _check_stopped(stop_event)
        _export_components(ev_dir, tmp_path, calc_ts)
        _check_stopped(stop_event)
        export_settle_summary(ev_dir, tmp_path, phase_records, sc_list, list_interval_s)
        _check_stopped(stop_event)
        _generate_schema_md(
            tmp_path,
            missing_warp_put,
            missing_settle,
            missing_resettle,
            missing_prom,
            missing_prom_status,
        )
    except Exception as exc:
        msg = remove_tmp_with_error(tmp_dir, str(exc), remove_all_fn)
        raise ExportError(msg) from exc

    if stop_event is not None and stop_event.is_set():
        msg = remove_tmp_with_error(tmp_dir, "export interrupted", remove_all_fn)
        raise ExportError(msg)

    swap_err = publish_dir_swap(
        tmp_dir,
        out_clean,
        rename_fn=rename_fn,
        remove_all_fn=remove_all_fn,
        stderr=err_stream,
    )
    if swap_err is not None:
        raise ExportError(swap_err)
