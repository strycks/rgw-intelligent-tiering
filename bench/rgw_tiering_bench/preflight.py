# SPDX-License-Identifier: LGPL-2.1-or-later
"""Preflight verification and run directory initialization for agent and lifecycle modes."""

from __future__ import annotations

import json
import sys
import threading
from collections.abc import Callable
from datetime import UTC, datetime
from pathlib import Path
from typing import Any, Protocol, TextIO

import boto3
from botocore.config import Config as BotoConfig
from botocore.exceptions import ClientError

from .config import (
    Config,
    LifecycleConfig,
    LifecycleTransition,
    parse_lifecycle_config,
)
from .io_util import atomic_write_bytes, atomic_write_json, format_rfc3339_utc, parse_rfc3339_utc
from .prom import PromClient, load_queries
from .runner import CommandError, Runner, RunOpts, ssh_argv
from .secret import Scanner
from .strict_readers import (
    check_warp_version_strict,
    parse_ceph_versions_strict,
    parse_docker_inspect_strict,
)
from .warp import Credentials, get_s3_credentials

EXPECTED_CEPH_VERSION = "21.2.2"
TOOL_VERSION = "1.0.0"

LC_OPTIONS = (
    "rgw_lc_debug_interval",
    "rgw_lc_max_worker",
    "rgw_lc_max_wp_worker",
    "rgw_lc_max_objs",
    "rgw_lifecycle_work_time",
    "rgw_lc_lock_max_time",
)

Clock = Callable[[], datetime]


def _utc_now() -> datetime:
    return datetime.now(UTC)


class PreflightError(RuntimeError):
    """Runtime failure during preflight checks."""


class S3BucketChecker(Protocol):
    """Minimal S3 bucket inspection interface for deterministic preflight testing."""

    def is_bucket_empty(self, bucket: str) -> bool: ...

    def get_bucket_lifecycle(self, bucket: str) -> tuple[LifecycleConfig | None, bool]: ...


class Boto3S3BucketChecker:
    """S3 bucket checker backed by boto3 using path-style addressing."""

    def __init__(self, endpoint: str, region: str, access_key: str, secret_key: str) -> None:
        self._client: Any = boto3.client(
            "s3",
            endpoint_url=endpoint,
            region_name=region,
            aws_access_key_id=access_key,
            aws_secret_access_key=secret_key,
            config=BotoConfig(s3={"addressing_style": "path"}),
        )

    def is_bucket_empty(self, bucket: str) -> bool:
        resp = self._client.list_objects_v2(Bucket=bucket, MaxKeys=1)
        return len(resp.get("Contents", [])) == 0

    def get_bucket_lifecycle(self, bucket: str) -> tuple[LifecycleConfig | None, bool]:
        try:
            resp = self._client.get_bucket_lifecycle_configuration(Bucket=bucket)
        except ClientError as exc:
            code = exc.response.get("Error", {}).get("Code", "")
            if code == "NoSuchLifecycleConfiguration":
                return None, False
            raise
        rules = resp.get("Rules", [])
        if len(rules) != 1:
            raise PreflightError(f"expected exactly 1 lifecycle rule, got {len(rules)}")
        rule = rules[0]
        rule_id = str(rule.get("ID", ""))
        if not rule_id.strip():
            raise PreflightError("rule ID is empty")
        status = str(rule.get("Status", ""))
        if status != "Enabled":
            raise PreflightError(f"rule status is {status}, expected Enabled")
        flt = rule.get("Filter")
        prefix = ""
        if isinstance(flt, dict):
            if any(k in flt for k in ("And", "Tag", "ObjectSizeGreaterThan", "ObjectSizeLessThan")):
                raise PreflightError("unsupported filter predicates in lifecycle rule")
            prefix = str(flt.get("Prefix", ""))
        elif "Prefix" in rule:
            prefix = str(rule["Prefix"])
        else:
            raise PreflightError("filter is missing")
        if prefix != "":
            raise PreflightError(f"prefix must be empty, got {prefix!r}")
        if any(
            k in rule
            for k in (
                "Expiration",
                "NoncurrentVersionExpiration",
                "NoncurrentVersionTransitions",
                "AbortIncompleteMultipartUpload",
            )
        ):
            raise PreflightError("unsupported lifecycle rule actions present")
        raw_trans = rule.get("Transitions", [])
        if not raw_trans:
            raise PreflightError("expected at least 1 transition")
        transitions: list[LifecycleTransition] = []
        prev_days = 0
        for idx, item in enumerate(raw_trans):
            days = item.get("Days")
            if type(days) is not int or days < 1:
                raise PreflightError("transition days must be >= 1")
            if idx > 0 and days <= prev_days:
                raise PreflightError("transition days must strictly increase")
            prev_days = days
            sc = str(item.get("StorageClass", ""))
            if not sc:
                raise PreflightError("transition storage class is empty")
            transitions.append(LifecycleTransition(days=days, storage_class=sc))
        return (
            LifecycleConfig(id=rule_id, status=status, prefix=prefix, transitions=transitions),
            True,
        )


def generate_run_id(clock: Clock | None = None) -> str:
    """Create a UTC run ID in YYYYMMDDTHHMMSSZ format."""
    now = (clock or _utc_now)().astimezone(UTC)
    return now.strftime("%Y%m%dT%H%M%SZ")


def build_host_cmd(cfg: Config, host_address: str, argv: list[str]) -> list[str]:
    """Return local argv or a properly quoted SSH command argv for remote hosts."""
    if host_address in ("local", "127.0.0.1", "localhost"):
        return list(argv)
    return ssh_argv(cfg.ssh, host_address, argv)


def check_ceph_versions(raw_json: bytes, expected_version: str = EXPECTED_CEPH_VERSION) -> None:
    """Validate ceph versions JSON shape, integer counts, and whole version match."""
    try:
        parse_ceph_versions_strict(raw_json, expected_version)
    except ValueError as exc:
        raise PreflightError(str(exc)) from exc


def check_warp_version(version_output: str, expected_version: str) -> None:
    try:
        check_warp_version_strict(version_output, expected_version)
    except ValueError as exc:
        raise PreflightError(str(exc)) from exc


def check_bucket_placement_and_empty(
    bucket_stats_raw: bytes, checker: S3BucketChecker, bucket: str
) -> None:
    """Ensure bucket stats has placement_rule == 'intelligent-tiering' and bucket is empty."""
    stripped = bucket_stats_raw.decode("utf-8", errors="replace").strip()
    if not stripped:
        raise PreflightError(f"bucket {bucket!r} does not exist or bucket stats is empty")
    try:
        stats = json.loads(stripped)
    except ValueError as exc:
        raise PreflightError(f"failed to parse bucket stats for {bucket!r}: {exc}") from exc
    if not isinstance(stats, dict):
        raise PreflightError(f"failed to parse bucket stats for {bucket!r}: expected object")
    placement = str(stats.get("placement_rule", ""))
    if placement != "intelligent-tiering":
        raise PreflightError(
            f"bucket {bucket!r} has placement rule {placement!r}, expected 'intelligent-tiering'"
        )
    if not checker.is_bucket_empty(bucket):
        raise PreflightError(f"bucket {bucket!r} is not empty")


def _diff_lifecycle(expected: LifecycleConfig | None, actual: LifecycleConfig | None) -> None:
    if expected is None or actual is None:
        raise PreflightError("one of lifecycle configurations is nil")
    if expected.id != actual.id:
        raise PreflightError(f"ID mismatch: expected {expected.id!r}, got {actual.id!r}")
    if expected.status != actual.status:
        raise PreflightError(
            f"Status mismatch: expected {expected.status!r}, got {actual.status!r}"
        )
    if expected.prefix != actual.prefix:
        raise PreflightError(
            f"Prefix mismatch: expected {expected.prefix!r}, got {actual.prefix!r}"
        )
    if len(expected.transitions) != len(actual.transitions):
        raise PreflightError(
            f"Transitions count mismatch: expected {len(expected.transitions)}, "
            f"got {len(actual.transitions)}"
        )
    for idx, (exp_t, act_t) in enumerate(
        zip(expected.transitions, actual.transitions, strict=True)
    ):
        if exp_t.days != act_t.days:
            raise PreflightError(
                f"Transitions[{idx}].Days mismatch: expected {exp_t.days}, got {act_t.days}"
            )
        if exp_t.storage_class != act_t.storage_class:
            raise PreflightError(
                f"Transitions[{idx}].StorageClass mismatch: "
                f"expected {exp_t.storage_class!r}, got {act_t.storage_class!r}"
            )


def _config_to_dict(cfg: Config) -> dict[str, Any]:
    out: dict[str, Any] = {
        "system": cfg.system,
        "evidence_root": cfg.evidence_root,
        "s3_endpoints": cfg.s3_endpoints,
        "s3_region": cfg.s3_region,
        "bucket": cfg.bucket,
        "target_storage_class": cfg.target_storage_class,
        "storage_classes": cfg.storage_classes,
        "warp_cmd": cfg.warp_cmd,
        "warp_version": cfg.warp_version,
        "object_size": cfg.object_size,
        "object_count": cfg.object_count,
        "put_concurrent": cfg.put_concurrent,
        "put_tail_duration": cfg.put_tail_duration,
        "get_duration": cfg.get_duration,
        "get_concurrent": cfg.get_concurrent,
        "list_interval_s": cfg.list_interval_s,
        "settle_timeout_s": cfg.settle_timeout_s,
        "stall_window_s": cfg.stall_window_s,
        "resettle_timeout_s": cfg.resettle_timeout_s,
        "max_container_age_s": cfg.max_container_age_s,
        "ceph_cmd": cfg.ceph_cmd,
        "docker_cmd": cfg.docker_cmd,
        "ssh": {"user": cfg.ssh.user, "options": cfg.ssh.options},
        "hosts": [
            {"name": h.name, "address": h.address, "components": h.components} for h in cfg.hosts
        ],
        "prometheus_step_s": cfg.prometheus_step_s,
        "provenance_file": cfg.provenance_file,
    }
    if cfg.lifecycle_config_file:
        out["lifecycle_config_file"] = cfg.lifecycle_config_file
    if cfg.rgw_daemons:
        out["rgw_daemons"] = cfg.rgw_daemons
    if cfg.agent_config_in_container:
        out["agent_config_in_container"] = cfg.agent_config_in_container
    if cfg.prometheus_url:
        out["prometheus_url"] = cfg.prometheus_url
    if cfg.grafana_url:
        out["grafana_url"] = cfg.grafana_url
    return out


def _write_bucket_lifecycle(
    lc_path: Path, present: bool | None, lc_cfg: LifecycleConfig | None, error: str = ""
) -> None:
    payload: dict[str, Any] = {"present": present}
    if lc_cfg is not None:
        payload["configuration"] = {
            "id": lc_cfg.id,
            "status": lc_cfg.status,
            "prefix": lc_cfg.prefix,
            "transitions": [
                {"days": t.days, "storage_class": t.storage_class} for t in lc_cfg.transitions
            ],
        }
    if error:
        payload["error"] = error
    atomic_write_json(lc_path, payload, indent=2)


def _run_common_tail(
    cfg: Config,
    run_dir: Path,
    pre_dir: Path,
    runner: Runner,
    run_id: str,
    day_seconds: int,
    day_seconds_source: str,
    clock_offsets: dict[str, float],
    images: list[dict[str, Any]],
    prov_parsed: dict[str, Any],
    now_fn: Clock,
    stop_event: threading.Event | None = None,
) -> None:
    res_warp = _run_preflight_cmd(runner, "warp-version", [*cfg.warp_cmd, "--version"], stop_event)
    check_warp_version(res_warp.stdout.decode("utf-8", errors="replace"), cfg.warp_version)

    _check_stopped(stop_event)
    prom_client = PromClient(cfg.prometheus_url)
    queries = load_queries()
    try:
        prom_client.check_availability(run_dir / "prometheus", queries, stop_event=stop_event)
    except InterruptedError as exc:
        raise PreflightError("preflight interrupted") from exc
    _check_stopped(stop_event)

    manifest = {
        "run_id": run_id,
        "tool_version": TOOL_VERSION,
        "start_time": format_rfc3339_utc(now_fn()),
        "bucket": cfg.bucket,
        "day_seconds": day_seconds,
        "object_count": cfg.object_count,
        "object_size": cfg.object_size,
        "configuration": _config_to_dict(cfg),
        "clock_offsets_s": clock_offsets,
        "images": images,
        "provenance": prov_parsed,
        "warnings": [],
        "system": cfg.system,
        "day_seconds_source": day_seconds_source,
    }
    atomic_write_json(run_dir / "manifest.json", manifest, indent=2)
    del pre_dir


def _run_lifecycle_preflight(
    cfg: Config,
    runner: Runner,
    run_id: str,
    run_dir: Path,
    pre_dir: Path,
    creds: Credentials,
    clock_offsets: dict[str, float],
    checker: S3BucketChecker | None,
    now_fn: Clock,
    stop_event: threading.Event | None = None,
) -> None:
    # 1. Confirm no tiering containers are running on any host.
    for host in cfg.hosts:
        h_dir = pre_dir / "containers" / host.name
        h_dir.mkdir(parents=True, exist_ok=True)
        cmd = build_host_cmd(
            cfg,
            host.address,
            [*cfg.docker_cmd, "ps", "--filter", "name=^rgw-tiering-", "--format", "{{.Names}}"],
        )
        res_ps = _run_preflight_cmd(runner, f"docker-ps-{host.name}", cmd, stop_event)
        atomic_write_bytes(h_dir / "docker_ps.txt", res_ps.stdout)
        trimmed = res_ps.stdout.decode("utf-8", errors="replace").strip()
        if trimmed:
            raise PreflightError(
                f"tiering containers are currently running on {host.name}: {trimmed}"
            )

    # 2. Confirm no Lua postrequest script is installed.
    res_script = _run_preflight_cmd(
        runner,
        "rgw-script-get",
        [*cfg.ceph_cmd, "radosgw-admin", "script", "get", "--context=postrequest"],
        stop_event,
        allow_exit_codes=[0, 1, 2, 22],
    )
    script_stdout = res_script.stdout.decode("utf-8", errors="replace")
    atomic_write_json(
        pre_dir / "rgw_script_postrequest.json",
        {"exit_code": res_script.exit_code, "stdout": script_stdout},
        indent=2,
    )
    if (
        res_script.exit_code != 0
        or script_stdout.strip() != "no script exists for context: postrequest"
    ):
        raise PreflightError(
            f"unexpected rgw script postrequest state "
            f"(exit {res_script.exit_code}, stdout {script_stdout.strip()!r})"
        )

    # 3. Read RGW LC configuration from every daemon.
    lc_cfg_map: dict[str, dict[str, str]] = {}
    expected_day_s: int | None = None
    for who in cfg.rgw_daemons:
        lc_cfg_map[who] = {}
        for opt in LC_OPTIONS:
            res_cfg = _run_preflight_cmd(
                runner,
                f"rgw-config-{who}-{opt}",
                [*cfg.ceph_cmd, "ceph", "config", "show", who, opt],
                stop_event,
                timeout_s=30.0,
            )
            val = res_cfg.stdout.decode("utf-8", errors="replace").strip()
            lc_cfg_map[who][opt] = val
            if opt == "rgw_lc_debug_interval":
                try:
                    sec = int(val)
                except ValueError as exc:
                    raise PreflightError(
                        f"invalid rgw_lc_debug_interval {val!r} for daemon {who}: "
                        "must be integer > 0"
                    ) from exc
                if sec <= 0:
                    raise PreflightError(
                        f"invalid rgw_lc_debug_interval {val!r} for daemon {who}: "
                        "must be integer > 0"
                    )
                if expected_day_s is None:
                    expected_day_s = sec
                elif sec != expected_day_s:
                    raise PreflightError(
                        f"mismatched rgw_lc_debug_interval between daemons: "
                        f"{sec} != {expected_day_s}"
                    )
    atomic_write_json(pre_dir / "rgw_lc_config.json", lc_cfg_map, indent=2)
    if expected_day_s is None:
        raise PreflightError("no rgw_daemons configured for lifecycle preflight")

    # 4. Optional provenance copy.
    prov_parsed: dict[str, Any] = {}
    if cfg.provenance_file:
        prov_raw = Path(cfg.provenance_file).read_bytes()
        prov_parsed = json.loads(prov_raw.decode("utf-8"))
        atomic_write_bytes(run_dir / "provenance.json", prov_raw)

    # 5. Bucket placement, emptiness, and active lifecycle verification.
    res_bucket = _run_preflight_cmd(
        runner,
        "bucket-stats",
        [*cfg.ceph_cmd, "radosgw-admin", "bucket", "stats", "--bucket", cfg.bucket],
        stop_event,
    )
    atomic_write_bytes(pre_dir / "bucket_stats.json", res_bucket.stdout)

    active_checker: S3BucketChecker = (
        checker
        if checker is not None
        else Boto3S3BucketChecker(
            cfg.s3_endpoints[0], cfg.s3_region, creds.access_key_id, creds.secret_access_key
        )
    )
    _check_stopped(stop_event)
    check_bucket_placement_and_empty(res_bucket.stdout, active_checker, cfg.bucket)

    _check_stopped(stop_event)
    lc_path = pre_dir / "bucket_lifecycle.json"
    try:
        actual_lc, present = active_checker.get_bucket_lifecycle(cfg.bucket)
    except Exception as exc:
        _write_bucket_lifecycle(lc_path, None, None, error=str(exc))
        raise PreflightError(f"failed to get bucket lifecycle configuration: {exc}") from exc
    if not present:
        _write_bucket_lifecycle(lc_path, False, None)
        raise PreflightError(
            f"bucket {cfg.bucket!r} has no lifecycle configuration; "
            "lifecycle system requires active lifecycle"
        )
    _write_bucket_lifecycle(lc_path, True, actual_lc)

    expected_lc = cfg.lifecycle
    if expected_lc is None and cfg.lifecycle_config_file:
        raw_lc = Path(cfg.lifecycle_config_file).read_bytes()
        expected_lc = parse_lifecycle_config(raw_lc, cfg.storage_classes, cfg.target_storage_class)
    _diff_lifecycle(expected_lc, actual_lc)

    res_lc_get = _run_preflight_cmd(
        runner,
        "rgw-lc-get",
        [*cfg.ceph_cmd, "radosgw-admin", "lc", "get", "--bucket", cfg.bucket],
        stop_event,
    )
    atomic_write_bytes(pre_dir / "rgw_lc_get.json", res_lc_get.stdout)
    res_lc_list = _run_preflight_cmd(
        runner, "rgw-lc-list", [*cfg.ceph_cmd, "radosgw-admin", "lc", "list"], stop_event
    )
    atomic_write_bytes(pre_dir / "rgw_lc_list.json", res_lc_list.stdout)

    _run_common_tail(
        cfg,
        run_dir,
        pre_dir,
        runner,
        run_id,
        expected_day_s,
        "rgw_lc_debug_interval",
        clock_offsets,
        [],
        prov_parsed,
        now_fn,
        stop_event,
    )


def _check_stopped(stop_event: threading.Event | None) -> None:
    if stop_event is not None and stop_event.is_set():
        raise PreflightError("preflight interrupted")


def _run_preflight_cmd(
    runner: Runner,
    name: str,
    argv: list[str],
    stop_event: threading.Event | None,
    *,
    allow_exit_codes: list[int] | None = None,
    timeout_s: float | None = None,
) -> Any:
    _check_stopped(stop_event)
    try:
        res = runner.run(
            name,
            argv,
            RunOpts(
                allow_exit_codes=allow_exit_codes or [],
                timeout_s=timeout_s,
                stop_event=stop_event,
            ),
        )
    except KeyboardInterrupt as exc:
        raise PreflightError("preflight interrupted") from exc
    _check_stopped(stop_event)
    return res


def execute_preflight(
    cfg: Config,
    runner: Runner,
    run_id: str,
    *,
    checker: S3BucketChecker | None = None,
    clock: Clock | None = None,
    stderr: TextIO | None = None,
    stop_event: threading.Event | None = None,
) -> None:
    """Run all preflight checks and initialize <evidence_root>/<run_id>."""
    _check_stopped(stop_event)
    err_stream = stderr if stderr is not None else sys.stderr
    now_fn = clock if clock is not None else _utc_now
    run_dir = Path(cfg.evidence_root) / run_id
    if run_dir.exists():
        raise PreflightError(f"run directory {str(run_dir)!r} already exists")
    run_dir.mkdir(parents=True)

    creds = get_s3_credentials()

    cfg_dir = run_dir / "config"
    cfg_dir.mkdir(parents=True, exist_ok=True)
    atomic_write_json(cfg_dir / "bench.json", _config_to_dict(cfg), indent=2)
    if cfg.system == "lifecycle" and cfg.lifecycle_config_file:
        atomic_write_bytes(cfg_dir / "lifecycle.json", Path(cfg.lifecycle_config_file).read_bytes())

    pre_dir = run_dir / "preflight"
    pre_dir.mkdir(parents=True, exist_ok=True)

    # Ceph versions and status snapshots.
    res_ver = _run_preflight_cmd(
        runner, "ceph-versions", [*cfg.ceph_cmd, "ceph", "versions", "-f", "json"], stop_event
    )
    atomic_write_bytes(pre_dir / "ceph_versions.json", res_ver.stdout)
    check_ceph_versions(res_ver.stdout)

    for name, fname, tail in (
        ("ceph-status", "ceph_status.json", ["ceph", "-s", "-f", "json"]),
        ("ceph-health", "ceph_health.json", ["ceph", "health", "detail", "-f", "json"]),
        ("ceph-df", "ceph_df.json", ["ceph", "df", "-f", "json"]),
        ("ceph-pools", "ceph_pools.json", ["ceph", "osd", "pool", "ls", "detail", "-f", "json"]),
        (
            "rgw-placement",
            "rgw_placement.json",
            ["radosgw-admin", "zonegroup", "placement", "list"],
        ),
    ):
        res = _run_preflight_cmd(runner, name, [*cfg.ceph_cmd, *tail], stop_event)
        atomic_write_bytes(pre_dir / fname, res.stdout)

    # Host clock offsets.
    clock_offsets: dict[str, float] = {}
    for host in cfg.hosts:
        t_before = now_fn().astimezone(UTC)
        res_date = _run_preflight_cmd(
            runner,
            f"date-{host.name}",
            build_host_cmd(cfg, host.address, ["date", "+%s.%N"]),
            stop_event,
        )
        t_after = now_fn().astimezone(UTC)
        date_str = res_date.stdout.decode("utf-8", errors="replace").strip()
        try:
            host_sec = float(date_str)
        except ValueError as exc:
            raise PreflightError(
                f"failed to parse host {host.name} date output {date_str!r}: {exc}"
            ) from exc
        mid_sec = (t_before.timestamp() + t_after.timestamp()) / 2.0
        clock_offsets[host.name] = host_sec - mid_sec

    if cfg.system == "lifecycle":
        _run_lifecycle_preflight(
            cfg,
            runner,
            run_id,
            run_dir,
            pre_dir,
            creds,
            clock_offsets,
            checker,
            now_fn,
            stop_event,
        )
        return

    # Agent mode: inspect running containers.
    now_utc = now_fn().astimezone(UTC)
    inspected: list[tuple[str, str, dict[str, Any]]] = []
    for host in cfg.hosts:
        h_cont_dir = pre_dir / "containers" / host.name
        h_cont_dir.mkdir(parents=True, exist_ok=True)
        for comp in host.components:
            c_name = f"rgw-tiering-{comp}"
            cmd = build_host_cmd(cfg, host.address, [*cfg.docker_cmd, "inspect", c_name])
            res_insp = _run_preflight_cmd(runner, f"inspect-{host.name}-{comp}", cmd, stop_event)
            atomic_write_bytes(h_cont_dir / f"{c_name}.json", res_insp.stdout)
            try:
                c_data, _cid, running, restarts = parse_docker_inspect_strict(res_insp.stdout)
            except ValueError as exc:
                raise PreflightError(
                    f"invalid inspect output for container {c_name} on {host.name}: {exc}"
                ) from exc
            state = c_data["State"]
            if not running:
                raise PreflightError(f"container {c_name} on {host.name} is not running")
            if restarts != 0:
                raise PreflightError(
                    f"container {c_name} on {host.name} has restarted (RestartCount={restarts})"
                )
            log_cfg = ((c_data.get("HostConfig") or {}).get("LogConfig")) or {}
            if log_cfg.get("Type") != "json-file":
                raise PreflightError(
                    f"container {c_name} on {host.name} does not use json-file log driver "
                    f"(uses {log_cfg.get('Type')})"
                )
            log_opts = log_cfg.get("Config") or {}
            if not log_opts.get("max-size") or not log_opts.get("max-file"):
                raise PreflightError(
                    f"container {c_name} on {host.name} uses json-file without "
                    "max-size/max-file (unbounded log)"
                )
            started_raw = state.get("StartedAt")
            if cfg.max_container_age_s > 0 and isinstance(started_raw, str) and started_raw:
                try:
                    started_at = parse_rfc3339_utc(started_raw)
                except ValueError as exc:
                    raise PreflightError(
                        f"invalid StartedAt timestamp for container {c_name} on {host.name}: {exc}"
                    ) from exc
                age_s = (now_utc - started_at).total_seconds()
                if age_s > cfg.max_container_age_s:
                    raise PreflightError(
                        f"container {c_name} on {host.name} is too old "
                        f"(started {age_s:.1f}s ago, max {cfg.max_container_age_s}s)"
                    )
            inspected.append((host.name, comp, c_data))

    # Provenance check.
    prov_raw = Path(cfg.provenance_file).read_bytes()
    prov_parsed = json.loads(prov_raw.decode("utf-8"))
    if not isinstance(prov_parsed, dict):
        raise PreflightError(f"failed to parse provenance file {cfg.provenance_file!r}")
    atomic_write_bytes(run_dir / "provenance.json", prov_raw)

    prov_images = prov_parsed.get("images")
    image_checks: list[dict[str, Any]] = []
    for host_name, comp, c_data in inspected:
        prov_id: str | None = None
        matches = False
        if isinstance(prov_images, dict):
            entry = prov_images.get(comp)
            if isinstance(entry, dict) and isinstance(entry.get("image_id"), str):
                candidate = entry["image_id"]
                if candidate:
                    prov_id = candidate
                    matches = c_data.get("Image") == candidate
        if not matches:
            err_stream.write(
                f"WARNING: image ID mismatch for {comp} on {host_name}: "
                f"running {c_data.get('Image')} != provenance {prov_id or 'null'}\n"
            )
        image_checks.append(
            {
                "host": host_name,
                "component": comp,
                "container_id": c_data.get("Id", ""),
                "running_image_id": c_data.get("Image", ""),
                "provenance_image_id": prov_id,
                "matches": matches,
            }
        )

    # mode get across all agent hosts.
    ag_hosts = cfg.agent_hosts()
    if not ag_hosts:
        raise PreflightError("no agent host configured")
    day_sec_list: list[tuple[str, int]] = []
    for ag_host in ag_hosts:
        label = "agent-mode-get" if len(ag_hosts) == 1 else f"agent-mode-get-{ag_host.name}"
        mode_cmd = build_host_cmd(
            cfg,
            ag_host.address,
            [
                *cfg.docker_cmd,
                "exec",
                "rgw-tiering-agent",
                "rgw-tiering-agent",
                "mode",
                "get",
                "--config",
                cfg.agent_config_in_container,
            ],
        )
        res_mode = _run_preflight_cmd(runner, label, mode_cmd, stop_event)
        mode_data = json.loads(res_mode.stdout.decode("utf-8", errors="replace"))
        ds = mode_data.get("day_seconds") if isinstance(mode_data, dict) else None
        if type(ds) is not int or ds <= 0:
            raise PreflightError(f"invalid day_seconds {ds!r} from agent mode get")
        day_sec_list.append((ag_host.name, ds))

    if any(val != day_sec_list[0][1] for _, val in day_sec_list[1:]):
        detail = ", ".join(f"{h}={v}" for h, v in day_sec_list)
        raise PreflightError(f"agents disagree on day_seconds: {detail}")
    day_seconds = day_sec_list[0][1]

    # Fetch container configs and secret scan each.
    scanner = Scanner()
    for host in cfg.hosts:
        h_cfg_dir = cfg_dir / host.name
        h_cfg_dir.mkdir(parents=True, exist_ok=True)
        for comp in host.components:
            c_name = f"rgw-tiering-{comp}"
            if comp == "agent":
                in_path = cfg.agent_config_in_container
            elif comp == "transitiond":
                in_path = "/opt/rgw-tiering/transition/config.json"
            else:
                in_path = f"/etc/rgw-tiering/{comp}.json"
            cat_cmd = build_host_cmd(
                cfg, host.address, [*cfg.docker_cmd, "exec", c_name, "cat", in_path]
            )
            res_cat = _run_preflight_cmd(
                runner, f"cat-config-{host.name}-{comp}", cat_cmd, stop_event
            )
            if not res_cat.stdout.decode("utf-8", errors="replace").strip():
                raise PreflightError(f"config for {c_name} on {host.name} is empty")
            dst_file = h_cfg_dir / f"{comp}.json"
            atomic_write_bytes(dst_file, res_cat.stdout)
            hits, unscannables = scanner.scan_file(dst_file)
            if hits or unscannables:
                raise PreflightError(
                    f"secret scan failed for container config {c_name} on {host.name} "
                    f"(hits: {hits}, unscannables: {unscannables})"
                )

    # Validate agent shard count and unique index permutation 0..N-1.
    expected_shards = len(ag_hosts)
    shard_records: list[dict[str, Any]] = []
    seen_indexes: dict[int, str] = {}
    for ag_host in ag_hosts:
        raw_cfg = json.loads((cfg_dir / ag_host.name / "agent.json").read_text(encoding="utf-8"))
        if not isinstance(raw_cfg, dict):
            raise PreflightError(f"invalid agent config for {ag_host.name}")
        sc_raw = raw_cfg.get("agent_shard_count", 1)
        si_raw = raw_cfg.get("agent_shard_index", 0)
        if type(sc_raw) is not int:
            raise PreflightError(
                f"agent {ag_host.name} has invalid agent_shard_count: must be a JSON integer"
            )
        if type(si_raw) is not int:
            raise PreflightError(
                f"agent {ag_host.name} has invalid agent_shard_index: must be a JSON integer"
            )
        if sc_raw != expected_shards:
            raise PreflightError(
                f"agent {ag_host.name} has agent_shard_count {sc_raw}, "
                f"expected {expected_shards} (number of agent hosts)"
            )
        if si_raw < 0 or si_raw >= sc_raw:
            raise PreflightError(
                f"agent {ag_host.name} has agent_shard_index {si_raw} outside [0,{sc_raw})"
            )
        if si_raw in seen_indexes:
            raise PreflightError(
                f"agents {seen_indexes[si_raw]} and {ag_host.name} share agent_shard_index {si_raw}"
            )
        seen_indexes[si_raw] = ag_host.name
        shard_records.append({"host": ag_host.name, "shard_count": sc_raw, "shard_index": si_raw})
    atomic_write_json(pre_dir / "agent_shards.json", shard_records, indent=2)

    # Bucket placement, emptiness, and no active lifecycle.
    res_bucket = _run_preflight_cmd(
        runner,
        "bucket-stats",
        [*cfg.ceph_cmd, "radosgw-admin", "bucket", "stats", "--bucket", cfg.bucket],
        stop_event,
    )
    atomic_write_bytes(pre_dir / "bucket_stats.json", res_bucket.stdout)

    active_checker: S3BucketChecker = (
        checker
        if checker is not None
        else Boto3S3BucketChecker(
            cfg.s3_endpoints[0], cfg.s3_region, creds.access_key_id, creds.secret_access_key
        )
    )
    _check_stopped(stop_event)
    check_bucket_placement_and_empty(res_bucket.stdout, active_checker, cfg.bucket)

    _check_stopped(stop_event)
    lc_path = pre_dir / "bucket_lifecycle.json"
    try:
        actual_lc, present = active_checker.get_bucket_lifecycle(cfg.bucket)
    except Exception as exc:
        _write_bucket_lifecycle(lc_path, None, None, error=str(exc))
        raise PreflightError(f"failed to get bucket lifecycle configuration: {exc}") from exc
    if present:
        _write_bucket_lifecycle(lc_path, True, actual_lc)
        raise PreflightError(
            f"bucket {cfg.bucket!r} has active lifecycle configuration; "
            "agent requires bucket with no lifecycle"
        )
    _write_bucket_lifecycle(lc_path, False, None)

    _run_common_tail(
        cfg,
        run_dir,
        pre_dir,
        runner,
        run_id,
        day_seconds,
        "agent_mode_get",
        clock_offsets,
        image_checks,
        prov_parsed,
        now_fn,
        stop_event,
    )


def run_preflight_command_error_wrap(
    cfg: Config,
    runner: Runner,
    run_id: str,
    *,
    checker: S3BucketChecker | None = None,
    clock: Clock | None = None,
    stderr: TextIO | None = None,
    stop_event: threading.Event | None = None,
) -> None:
    """Wrapper converting CommandError/OSError/ValueError into PreflightError."""
    try:
        execute_preflight(
            cfg, runner, run_id, checker=checker, clock=clock, stderr=stderr, stop_event=stop_event
        )
    except PreflightError:
        raise
    except (CommandError, OSError, ValueError) as exc:
        raise PreflightError(str(exc)) from exc
