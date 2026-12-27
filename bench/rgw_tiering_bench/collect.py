# SPDX-License-Identifier: LGPL-2.1-or-later
"""Post-run evidence collection (in-place port of the Go collect package)."""

from __future__ import annotations

import errno
import io
import json
import os
import shutil
import stat
import threading
from collections.abc import Callable
from datetime import timedelta
from pathlib import Path
from typing import Any

from .config import Config
from .io_util import (
    atomic_write_bytes,
    atomic_write_json,
    format_rfc3339_utc_ns,
    parse_rfc3339_utc_ns,
)
from .logparse import parse_reader
from .phases import PhaseRecord, get_last_phase_bounds_ns, read_all
from .preflight import build_host_cmd
from .prom import PromClient, load_queries
from .runner import CommandError, Runner, RunOpts
from .strict_readers import parse_docker_inspect_strict, parse_prom_query_response_strict

_INCOMPLETE_MARKER = "collect.incomplete"
_AddError = Callable[..., None]


class CollectError(RuntimeError):
    """Raised when collect fails or completes with one or more recorded evidence errors."""


def _is_stopped(stop_event: threading.Event | None) -> bool:
    return stop_event is not None and stop_event.is_set()


def _remove_target(step: str, path: Path, add_error: _AddError) -> None:
    try:
        st = os.lstat(path)
    except OSError as exc:
        if exc.errno != errno.ENOENT:
            add_error(step, f"failed to stat prior output {path}: {exc}")
        return
    if stat.S_ISDIR(st.st_mode):
        # Leave directory collisions intact so writing later fails and records an error.
        return
    try:
        os.unlink(path)
    except OSError as exc:
        if exc.errno != errno.ENOENT:
            add_error(step, f"failed to remove prior output {path}: {exc}")


def _clean_dir(
    directory: Path, add_error: _AddError, *, include_dirs: bool, host: str = ""
) -> None:
    try:
        with os.scandir(directory) as it:
            for entry in it:
                is_dir = entry.is_dir(follow_symlinks=False)
                if is_dir and not include_dirs:
                    continue
                try:
                    shutil.rmtree(entry.path) if is_dir else os.unlink(entry.path)
                except OSError as exc:
                    if exc.errno != errno.ENOENT:
                        add_error(
                            "logs", f"failed to remove prior artifact {entry.path}: {exc}", host
                        )
    except OSError as exc:
        if exc.errno != errno.ENOENT:
            add_error("logs", f"failed to scan logs dir {directory}: {exc}", host)


def _read_preflight_ids(rdir: Path, add_error: _AddError) -> dict[str, str]:
    ids: dict[str, str] = {}
    manifest_path = rdir / "manifest.json"
    if not manifest_path.exists():
        return ids
    try:
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    except (OSError, ValueError) as exc:
        add_error("manifest", f"failed to read manifest.json: {exc}")
        return ids
    if not isinstance(manifest, dict):
        add_error("manifest", "failed to unmarshal manifest.json: expected object")
        return ids
    raw_images = manifest.get("images")
    if raw_images is None:
        return ids
    if not isinstance(raw_images, list):
        add_error(
            "manifest",
            f"failed to unmarshal manifest.json: field 'images' must be array, "
            f"got {type(raw_images).__name__}",
        )
        return ids
    for img in raw_images:
        if not isinstance(img, dict):
            add_error(
                "manifest",
                f"failed to unmarshal manifest.json: images entry must be object, "
                f"got {type(img).__name__}",
            )
            return {}
        host = img.get("host")
        comp = img.get("component")
        cid = img.get("container_id")
        if (
            (host is not None and not isinstance(host, str))
            or (comp is not None and not isinstance(comp, str))
            or (cid is not None and not isinstance(cid, str))
        ):
            add_error("manifest", "failed to unmarshal manifest.json: image fields must be strings")
            return {}
        ids[f"{host or ''}/rgw-tiering-{comp or ''}"] = cid or ""
    return ids


def _read_phase_bounds(phases_path: Path) -> tuple[list[PhaseRecord], int | None, int | None, str]:
    if not phases_path.exists():
        return [], None, None, "phases.jsonl does not exist"
    try:
        records = read_all(phases_path)
    except (OSError, ValueError) as exc:
        return [], None, None, f"failed to read phases.jsonl: {exc}"
    put_start_ns: int | None = None
    last_end_ns: int | None = None
    for rec in records:
        if rec.phase == "put" and rec.event == "start" and rec.ts_ns is not None:
            put_start_ns = rec.ts_ns
        if (
            rec.event == "end"
            and rec.ts_ns is not None
            and (last_end_ns is None or rec.ts_ns > last_end_ns)
        ):
            last_end_ns = rec.ts_ns
    if put_start_ns is None:
        return records, None, None, "no put start found in phases.jsonl"
    if last_end_ns is None:
        return records, None, None, "no phase end found in phases.jsonl"
    if last_end_ns <= put_start_ns:
        err = (
            f"lastEnd ({format_rfc3339_utc_ns(last_end_ns)}) is not after "
            f"putStart ({format_rfc3339_utc_ns(put_start_ns)})"
        )
        return records, None, None, err
    return records, put_start_ns, last_end_ns, ""


def _collect_lifecycle_commands(
    cfg: Config,
    post_dir: Path,
    runner: Runner,
    add_error: _AddError,
    stop_event: threading.Event | None,
) -> bool:
    specs = (
        ("rgw_lc_list", "rgw-lc-list", "rgw_lc_list.json", ["radosgw-admin", "lc", "list"]),
        (
            "rgw_lc_get",
            "rgw-lc-get",
            "rgw_lc_get.json",
            ["radosgw-admin", "lc", "get", "--bucket", cfg.bucket],
        ),
        (
            "bucket_stats",
            "bucket-stats",
            "bucket_stats.json",
            ["radosgw-admin", "bucket", "stats", "--bucket", cfg.bucket],
        ),
        ("ceph_status", "ceph-status", "ceph_status.json", ["ceph", "-s", "-f", "json"]),
        (
            "ceph_health",
            "ceph-health",
            "ceph_health.json",
            ["ceph", "health", "detail", "-f", "json"],
        ),
    )
    for step, name, fname, args in specs:
        out_path = post_dir / fname
        _remove_target(step, out_path, add_error)
        if _is_stopped(stop_event):
            add_error(step, "collect interrupted")
            return True
        try:
            res = runner.run(name, [*cfg.ceph_cmd, *args], RunOpts(stop_event=stop_event))
            atomic_write_bytes(out_path, res.stdout)
        except KeyboardInterrupt:
            add_error(step, "collect interrupted")
            return True
        except (CommandError, OSError) as exc:
            add_error(step, f"command {name} failed: {exc}")
    return False


def _collect_containers(
    cfg: Config,
    rdir: Path,
    logs_dir: Path,
    containers_post_dir: Path,
    runner: Runner,
    preflight_ids: dict[str, str],
    add_error: _AddError,
    stop_event: threading.Event | None,
) -> tuple[list[dict[str, Any]], bool]:
    checks: list[dict[str, Any]] = []
    interrupted = False
    for host in cfg.hosts:
        if _is_stopped(stop_event):
            add_error("signal", "collect interrupted", host.name)
            interrupted = True
            break
        h_logs_dir = logs_dir / host.name
        h_post_dir = containers_post_dir / host.name
        try:
            h_logs_dir.mkdir(parents=True, exist_ok=True)
        except OSError as exc:
            add_error("logs", f"failed to create host logs dir {h_logs_dir}: {exc}", host.name)
        else:
            _clean_dir(h_logs_dir, add_error, include_dirs=True, host=host.name)
        try:
            h_post_dir.mkdir(parents=True, exist_ok=True)
        except OSError as exc:
            add_error("inspect", f"failed to create host post dir {h_post_dir}: {exc}", host.name)

        for comp in host.components:
            if _is_stopped(stop_event):
                add_error("signal", "collect interrupted", host.name)
                interrupted = True
                break
            c_name = f"rgw-tiering-{comp}"
            key = f"{host.name}/{c_name}"
            if not preflight_ids.get(key):
                pre_path = rdir / "preflight" / "containers" / host.name / f"{c_name}.json"
                if pre_path.is_file():
                    try:
                        _, pre_id, _, _ = parse_docker_inspect_strict(
                            pre_path.read_bytes(), allow_single_object=True
                        )
                        preflight_ids[key] = pre_id
                    except (OSError, ValueError):
                        pass

            inspect_file = h_post_dir / f"{c_name}.json"
            _remove_target("inspect", inspect_file, add_error)
            post_id, running, restarts, parse_err = "", False, -1, ""
            try:
                cmd = build_host_cmd(cfg, host.address, [*cfg.docker_cmd, "inspect", c_name])
                res = runner.run(f"inspect-{host.name}-{comp}", cmd, RunOpts(stop_event=stop_event))
                if not res.stdout:
                    add_error("inspect", "docker inspect stdout is empty", host.name, c_name)
                else:
                    try:
                        atomic_write_bytes(inspect_file, res.stdout)
                    except OSError as exc:
                        add_error(
                            "inspect", f"failed to write inspect json: {exc}", host.name, c_name
                        )
                    try:
                        _, post_id, running, restarts = parse_docker_inspect_strict(
                            res.stdout, allow_single_object=True
                        )
                    except ValueError as exc:
                        parse_err = str(exc)
                        add_error(
                            "inspect", f"invalid docker inspect JSON: {exc}", host.name, c_name
                        )
            except KeyboardInterrupt:
                add_error("signal", "collect interrupted", host.name, c_name)
                interrupted = True
                break
            except (CommandError, OSError) as exc:
                add_error("inspect", f"docker inspect failed: {exc}", host.name, c_name)

            if _is_stopped(stop_event):
                add_error("signal", "collect interrupted", host.name, c_name)
                interrupted = True
                break

            stdout_file = h_logs_dir / f"{c_name}.stdout.log"
            stderr_file = h_logs_dir / f"{c_name}.stderr.log"
            _remove_target("logs", stdout_file, add_error)
            _remove_target("logs", stderr_file, add_error)
            try:
                cmd = build_host_cmd(
                    cfg, host.address, [*cfg.docker_cmd, "logs", "--timestamps", c_name]
                )
                res = runner.run(f"logs-{host.name}-{comp}", cmd, RunOpts(stop_event=stop_event))
                if not res.stdout:
                    add_error("logs", "docker logs stdout is empty", host.name, c_name)
                else:
                    try:
                        atomic_write_bytes(stdout_file, res.stdout)
                    except OSError as exc:
                        add_error("logs", f"failed to write stdout log: {exc}", host.name, c_name)
                    else:
                        if comp == "agent":
                            parsed = parse_reader(io.BytesIO(res.stdout), "agent")
                            if not parsed.entries or parsed.entries[0].event != "startup":
                                add_error(
                                    "logs",
                                    "agent log head lost "
                                    "(startup event missing; log rotated or truncated)",
                                    host.name,
                                    c_name,
                                )
                if res.stderr:
                    try:
                        atomic_write_bytes(stderr_file, res.stderr)
                    except OSError as exc:
                        add_error("logs", f"failed to write stderr log: {exc}", host.name, c_name)
            except KeyboardInterrupt:
                add_error("signal", "collect interrupted", host.name, c_name)
                interrupted = True
                break
            except (CommandError, OSError, ValueError) as exc:
                add_error("logs", f"docker logs failed: {exc}", host.name, c_name)

            pref_id = preflight_ids.get(key, "")
            ok = bool(
                not parse_err and pref_id and pref_id == post_id and running and restarts == 0
            )
            checks.append(
                {
                    "host": host.name,
                    "container": c_name,
                    "preflight_id": pref_id,
                    "post_id": post_id,
                    "running": running,
                    "restart_count": restarts,
                    "ok": ok,
                }
            )
            if not ok:
                detail = parse_err or (
                    f"preflight_id={pref_id!r} post_id={post_id!r} "
                    f"running={running} restart_count={restarts}"
                )
                add_error(
                    "containers_check", f"container check failed: {detail}", host.name, c_name
                )
    return checks, interrupted


def run_collect(
    cfg: Config,
    run_dir: str | Path,
    runner: Runner,
    *,
    stop_event: threading.Event | None = None,
) -> None:
    """Collect post-run evidence in place, matching Go's step order.

    Creates collect.incomplete first and removes it last (after publishing
    post/collect_errors.json) so an interrupted collect cannot look finished.
    Repeating collect replaces earlier outputs in place, including on failure;
    files not written by collect (outside the log directories) are left alone.
    """
    if not str(run_dir).strip():
        raise CollectError("run_dir is required")

    rdir = Path(run_dir)
    post_dir, logs_dir, prom_dir, grafana_dir = (
        rdir / "post",
        rdir / "logs",
        rdir / "prometheus",
        rdir / "grafana",
    )
    containers_post_dir = post_dir / "containers"
    incomplete_path = rdir / _INCOMPLETE_MARKER

    try:
        rdir.mkdir(parents=True, exist_ok=True)
        atomic_write_bytes(incomplete_path, b"")
    except OSError as exc:
        raise CollectError(f"failed to create {incomplete_path}: {exc}") from exc

    errors: list[dict[str, str]] = []

    def add_error(step: str, msg: str, host: str = "", container: str = "") -> None:
        entry: dict[str, str] = {"step": step, "error": msg}
        if host:
            entry["host"] = host
        if container:
            entry["container"] = container
        errors.append(entry)

    # 0. Remove prior collect_errors.json, create all dirs (incl. empty logs/), clean logs.
    _remove_target("collect_errors", post_dir / "collect_errors.json", add_error)
    for directory in (post_dir, logs_dir, containers_post_dir, prom_dir, grafana_dir):
        try:
            directory.mkdir(parents=True, exist_ok=True)
        except OSError as exc:
            add_error("mkdir", f"failed to create directory {directory}: {exc}")
    _clean_dir(logs_dir, add_error, include_dirs=False)

    try:
        queries = load_queries()
    except (OSError, ValueError) as exc:
        queries = []
        add_error("prometheus", f"failed to load queries: {exc}")

    preflight_ids = _read_preflight_ids(rdir, add_error)

    # 1. Lifecycle commands or per-host container inspect + logs.
    container_checks: list[dict[str, Any]] = []
    interrupted = False
    if _is_stopped(stop_event):
        interrupted = True
        add_error("signal", "collect interrupted")
    elif cfg.system == "lifecycle":
        interrupted = _collect_lifecycle_commands(cfg, post_dir, runner, add_error, stop_event)
    else:
        container_checks, interrupted = _collect_containers(
            cfg, rdir, logs_dir, containers_post_dir, runner, preflight_ids, add_error, stop_event
        )

    cc_path = post_dir / "containers_check.json"
    _remove_target("containers_check", cc_path, add_error)
    try:
        atomic_write_json(cc_path, container_checks, indent=2)
    except OSError as exc:
        add_error("containers_check", f"failed to write containers_check.json: {exc}")

    # 2. Clean prior Prometheus outputs and query using nanosecond phase bounds.
    for q in queries:
        _remove_target("prometheus", prom_dir / f"{q.id}.json", add_error)
    _remove_target("prometheus", prom_dir / "status.json", add_error)

    phase_records, put_start_ns, last_end_ns, bounds_err = _read_phase_bounds(rdir / "phases.jsonl")
    statuses: list[dict[str, str]] = []

    def record_query(qid: str, body: bytes, status: str, reason: str = "") -> None:
        try:
            atomic_write_bytes(prom_dir / f"{qid}.json", body)
        except OSError as exc:
            add_error("prometheus", f"failed to write {qid}.json: {exc}")
            statuses.append(
                {"id": qid, "status": "ERROR", "reason": f"failed to write response: {exc}"}
            )
        else:
            entry: dict[str, str] = {"id": qid, "status": status}
            if reason:
                entry["reason"] = reason
            statuses.append(entry)

    if _is_stopped(stop_event):
        interrupted = True
        add_error("signal", "collect interrupted")
    elif bounds_err:
        add_error("phases", bounds_err)
        for q in queries:
            if not cfg.prometheus_url:
                record_query(
                    q.id,
                    b'{"status": "SKIPPED", "reason": "prometheus disabled"}',
                    "SKIPPED",
                    "prometheus disabled",
                )
            else:
                reason = f"phase bounds unavailable: {bounds_err}"
                record_query(
                    q.id,
                    json.dumps({"status": "ERROR", "error": reason}).encode("utf-8"),
                    "ERROR",
                    reason,
                )
    elif not cfg.prometheus_url:
        for q in queries:
            record_query(
                q.id,
                b'{"status": "SKIPPED", "reason": "prometheus disabled"}',
                "SKIPPED",
                "prometheus disabled",
            )
    else:
        assert put_start_ns is not None and last_end_ns is not None
        prom_start = parse_rfc3339_utc_ns(format_rfc3339_utc_ns(put_start_ns))[0] - timedelta(
            minutes=5
        )
        prom_end = parse_rfc3339_utc_ns(format_rfc3339_utc_ns(last_end_ns))[0] + timedelta(
            minutes=5
        )
        client = PromClient(cfg.prometheus_url)
        for q in queries:
            if _is_stopped(stop_event):
                interrupted = True
                add_error("signal", "collect interrupted")
                break
            body, err_msg = client.query_range(q.expr, prom_start, prom_end, cfg.prometheus_step_s)
            if err_msg is not None:
                add_error("prometheus", f"query {q.id} error: {err_msg}")
                payload = body or json.dumps({"status": "ERROR", "error": err_msg}).encode("utf-8")
                record_query(q.id, payload, "ERROR", err_msg)
            else:
                status, reason, _ = parse_prom_query_response_strict(body)
                if status == "ERROR":
                    add_error("prometheus", f"query {q.id} error: {reason}")
                record_query(q.id, body, status, reason)

    try:
        atomic_write_json(prom_dir / "status.json", statuses, indent=2)
    except OSError as exc:
        add_error("prometheus", f"failed to write status.json: {exc}")

    # 3. Grafana links (only when phase bounds are valid).
    links_path = grafana_dir / "links.txt"
    _remove_target("grafana", links_path, add_error)
    try:
        (grafana_dir / "screenshots").mkdir(parents=True, exist_ok=True)
    except OSError as exc:
        add_error("grafana", f"failed to create screenshots dir: {exc}")
    if not bounds_err and cfg.grafana_url:
        base_g = cfg.grafana_url.rstrip("/")
        links = [
            f"{ph}: {base_g}/d/tiering-overview"
            f"?from={s_ns // 1_000_000}&to={e_ns // 1_000_000}&var-phase={ph}"
            for ph in ("put", "settle", "get", "resettle")
            for s_ns, e_ns, _, found in [get_last_phase_bounds_ns(phase_records, ph)]
            if found and s_ns is not None and e_ns is not None
        ]
        if links:
            try:
                atomic_write_bytes(links_path, ("\n".join(links) + "\n").encode("utf-8"))
            except OSError as exc:
                add_error("grafana", f"failed to write links.txt: {exc}")

    # 4. Decide once whether the run was interrupted, so the exit code and the marker always agree.
    if not interrupted and _is_stopped(stop_event):
        interrupted = True
        add_error("signal", "collect interrupted")
    # Publish post/collect_errors.json; clear collect.incomplete only when not interrupted.
    ce_path = post_dir / "collect_errors.json"
    try:
        atomic_write_json(ce_path, errors, indent=2)
    except OSError as exc:
        raise CollectError(f"failed to publish {ce_path}: {exc}") from exc
    if not interrupted and _is_stopped(stop_event):
        interrupted = True
        add_error("signal", "collect interrupted")
    if not interrupted:
        try:
            incomplete_path.unlink(missing_ok=True)
        except OSError as exc:
            raise CollectError(f"failed to remove {incomplete_path}: {exc}") from exc

    if errors:
        summary = "; ".join(f"{e.get('step', 'unknown')}: {e.get('error', '')}" for e in errors)
        raise CollectError(f"collect completed with {len(errors)} error(s): {summary}")
