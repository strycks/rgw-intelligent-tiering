# SPDX-License-Identifier: LGPL-2.1-or-later
"""Warp put/get execution, environment-only S3 credentials, and boto3 bucket listing."""

from __future__ import annotations

import json
import os
import sys
import threading
import time
from collections.abc import Callable
from dataclasses import dataclass
from datetime import UTC, datetime
from pathlib import Path
from typing import Any, Protocol, TextIO
from urllib.parse import urlparse

import boto3
from botocore.config import Config as BotoConfig

from .config import Config, ConfigError
from .io_util import atomic_write_bytes, atomic_write_json, format_rfc3339_utc, update_manifest
from .phases import Recorder
from .runner import CommandError, Runner, RunOpts
from .strict_json import parse_go_duration_ns

Clock = Callable[[], datetime]


def _utc_now() -> datetime:
    return datetime.now(UTC)


class WarpError(RuntimeError):
    """Runtime failure during warp put or warp get."""


@dataclass(slots=True)
class Credentials:
    access_key_id: str
    secret_access_key: str


@dataclass(slots=True)
class BucketObject:
    key: str
    storage_class: str
    size: int = 0


class S3Lister(Protocol):
    """Minimal S3 bucket listing interface for deterministic testing."""

    def list_all_objects(self, bucket: str) -> list[BucketObject]: ...


class Boto3S3Lister:
    """S3 object lister backed by boto3 using path-style addressing."""

    def __init__(
        self,
        endpoint: str,
        region: str,
        access_key: str,
        secret_key: str,
        *,
        connect_timeout_s: float = 30.0,
        read_timeout_s: float = 60.0,
    ) -> None:
        self._endpoint = endpoint
        self._region = region
        self._access_key = access_key
        self._secret_key = secret_key
        self._connect_timeout_s = connect_timeout_s
        self._read_timeout_s = read_timeout_s
        self._client: Any = self._make_client(connect_timeout_s, read_timeout_s)

    def _make_client(self, connect_timeout_s: float, read_timeout_s: float) -> Any:
        return boto3.client(
            "s3",
            endpoint_url=self._endpoint,
            region_name=self._region,
            aws_access_key_id=self._access_key,
            aws_secret_access_key=self._secret_key,
            config=BotoConfig(
                s3={"addressing_style": "path"},
                connect_timeout=connect_timeout_s,
                read_timeout=read_timeout_s,
                retries={"total_max_attempts": 1},
            ),
        )

    def list_all_objects(
        self,
        bucket: str,
        *,
        deadline: float | None = None,
        stop_event: threading.Event | None = None,
    ) -> list[BucketObject]:
        objects: list[BucketObject] = []
        token: str | None = None
        while True:
            if stop_event is not None and stop_event.is_set():
                raise InterruptedError("listing interrupted")
            client = self._client
            if deadline is not None:
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise TimeoutError("listing deadline exceeded")
                # Share the remaining budget across connect and read timeouts.
                half = max(0.05, remaining / 2.0)
                ct = min(self._connect_timeout_s, half)
                rt = min(self._read_timeout_s, half)
                client = self._make_client(ct, rt)
            kwargs: dict[str, Any] = {"Bucket": bucket}
            if token is not None:
                kwargs["ContinuationToken"] = token
            resp = client.list_objects_v2(**kwargs)
            for item in resp.get("Contents", []):
                sc = item.get("StorageClass") or "STANDARD"
                objects.append(
                    BucketObject(
                        key=str(item["Key"]),
                        storage_class=str(sc),
                        size=int(item.get("Size", 0)),
                    )
                )
            if resp.get("IsTruncated") and resp.get("NextContinuationToken"):
                token = str(resp["NextContinuationToken"])
            else:
                break
        return objects


def get_s3_credentials(env: dict[str, str] | None = None) -> Credentials:
    """Read AWS_ACCESS_KEY_ID and AWS_SECRET_ACCESS_KEY from process environment."""
    source = os.environ if env is None else env
    ak = source.get("AWS_ACCESS_KEY_ID", "")
    sk = source.get("AWS_SECRET_ACCESS_KEY", "")
    if not ak or not sk:
        raise ConfigError(
            "missing S3 credentials: AWS_ACCESS_KEY_ID and AWS_SECRET_ACCESS_KEY "
            "must be set in process environment"
        )
    return Credentials(access_key_id=ak, secret_access_key=sk)


def get_warp_env(env: dict[str, str] | None = None) -> list[str]:
    """Return WARP_ACCESS_KEY and WARP_SECRET_KEY derived solely from AWS credentials."""
    creds = get_s3_credentials(env)
    return [
        f"WARP_ACCESS_KEY={creds.access_key_id}",
        f"WARP_SECRET_KEY={creds.secret_access_key}",
    ]


def update_run_manifest(
    run_dir: str | Path, update_fn: Callable[[dict[str, Any]], None]
) -> dict[str, Any]:
    """Read an existing manifest.json, apply update_fn, and write it via update_manifest."""
    manifest_path = Path(run_dir) / "manifest.json"
    raw = json.loads(manifest_path.read_text(encoding="utf-8"))
    if not isinstance(raw, dict):
        raise ValueError(f"{manifest_path}: expected JSON object")
    updates: dict[str, Any] = dict(raw)
    update_fn(updates)
    return update_manifest(run_dir, updates)


def format_endpoints(endpoints: list[str]) -> tuple[str, bool]:
    """Strip URL schemes for warp --host and report whether any endpoint uses HTTPS."""
    hosts: list[str] = []
    use_tls = False
    for ep in endpoints:
        parsed = urlparse(ep)
        if parsed.scheme == "https":
            use_tls = True
        host = parsed.netloc if parsed.netloc else ep
        hosts.append(host)
    return ",".join(hosts), use_tls


def build_warp_put_args(cfg: Config, benchdata_prefix: str) -> list[str]:
    """Build argv for warp put (warp get prepare phase with --objects and --noclear)."""
    hosts, use_tls = format_endpoints(cfg.s3_endpoints)
    args = [*cfg.warp_cmd, "get", "--host", hosts, "--host-select", "roundrobin"]
    if use_tls:
        args.append("--tls")
    args.extend(
        [
            "--lookup",
            "path",
            "--region",
            cfg.s3_region,
            "--bucket",
            cfg.bucket,
            "--objects",
            str(cfg.object_count),
            "--obj.size",
            cfg.object_size,
            "--concurrent",
            str(cfg.put_concurrent),
            "--duration",
            cfg.put_tail_duration,
            "--noclear",
            "--full",
            "--benchdata",
            benchdata_prefix,
        ]
    )
    return args


def build_warp_get_args(cfg: Config, benchdata_prefix: str) -> list[str]:
    """Build argv for warp get against existing bucket objects."""
    hosts, use_tls = format_endpoints(cfg.s3_endpoints)
    args = [*cfg.warp_cmd, "get", "--host", hosts, "--host-select", "roundrobin"]
    if use_tls:
        args.append("--tls")
    args.extend(
        [
            "--lookup",
            "path",
            "--region",
            cfg.s3_region,
            "--bucket",
            cfg.bucket,
            "--list-existing",
            "--concurrent",
            str(cfg.get_concurrent),
            "--duration",
            cfg.get_duration,
            "--noclear",
            "--full",
            "--benchdata",
            benchdata_prefix,
        ]
    )
    return args


def _duration_seconds(duration_ns: int, raw: str) -> float:
    if duration_ns > 0:
        return duration_ns / 1_000_000_000.0
    if raw:
        try:
            parsed = parse_go_duration_ns(raw)
            if parsed > 0:
                return parsed / 1_000_000_000.0
        except ValueError:
            pass
    return 0.0


def _warp_timeout_s(duration_ns: int, raw: str) -> float:
    return _duration_seconds(duration_ns, raw) + 300.0


def _analyze_timeout_s(duration_ns: int, raw: str) -> float:
    return max(300.0, _duration_seconds(duration_ns, raw) + 60.0)


def _fail_phase(rec: Recorder, phase: str, msg: str) -> WarpError:
    try:
        rec.end_phase(phase, "FAILED")
    except OSError as end_exc:
        return WarpError(f"{msg}; failed to record FAILED end: {end_exc}")
    return WarpError(msg)


def _run_warp_analyze(
    phase: str,
    cfg: Config,
    run_dir: Path,
    phase_dir: Path,
    benchdata_file: Path,
    runner: Runner,
    stderr: TextIO,
    *,
    timeout_s: float,
    stop_event: threading.Event | None = None,
) -> None:
    analyze_args = [*cfg.warp_cmd, "analyze", "--json", str(benchdata_file)]
    try:
        res = runner.run(
            f"warp-analyze-{phase}",
            analyze_args,
            RunOpts(timeout_s=timeout_s, stop_event=stop_event),
        )
    except KeyboardInterrupt as exc:
        raise WarpError(f"warp analyze {phase} interrupted") from exc
    except CommandError as exc:
        transcript = exc.result.transcript_file
        if not transcript:
            raise WarpError("analyze transcript path is empty") from exc
        stderr.write(f"WARNING: warp analyze failed: {exc}\n")

        def _append_warning(manifest: dict[str, Any]) -> None:
            existing = manifest.get("warnings")
            warnings = list(existing) if isinstance(existing, list) else []
            warnings.append(
                {
                    "phase": phase,
                    "warning": "warp analyze failed",
                    "transcript": transcript,
                }
            )
            manifest["warnings"] = warnings

        try:
            update_run_manifest(run_dir, _append_warning)
        except (OSError, ValueError) as m_exc:
            raise WarpError(f"failed to update manifest with analyze warning: {m_exc}") from m_exc
        return
    except (OSError, RuntimeError) as exc:
        raise WarpError(f"failed to run warp analyze: {exc}") from exc

    analyze_path = phase_dir / "analyze.json"
    if analyze_path.is_dir():
        raise WarpError(f"failed to publish {analyze_path}: path is a directory")
    try:
        atomic_write_bytes(analyze_path, res.stdout)
    except OSError as exc:
        raise WarpError(f"failed to publish {analyze_path}: {exc}") from exc


def run_put(
    cfg: Config,
    run_dir: str | Path,
    runner: Runner,
    rec: Recorder,
    lister: S3Lister,
    *,
    clock: Clock | None = None,
    stderr: TextIO | None = None,
    stop_event: threading.Event | None = None,
) -> None:
    """Execute the warp put phase, analyze benchdata, list bucket, and update manifest."""
    err_stream = stderr if stderr is not None else sys.stderr
    now_fn = clock if clock is not None else _utc_now
    rdir = Path(run_dir)
    if not (rdir / "manifest.json").exists():
        raise WarpError(f"manifest.json missing in run dir: {rdir}")

    put_dir = rdir / "warp" / "put"
    if put_dir.is_dir() and any(put_dir.iterdir()):
        raise WarpError("warp/put directory already exists and is non-empty")
    put_dir.mkdir(parents=True, exist_ok=True)

    benchdata_prefix = str(put_dir / "warp-put")
    args = build_warp_put_args(cfg, benchdata_prefix)
    env = get_warp_env()
    put_timeout_s = _warp_timeout_s(cfg.put_tail_duration_ns, cfg.put_tail_duration)
    analyze_timeout_s = _analyze_timeout_s(cfg.put_tail_duration_ns, cfg.put_tail_duration)

    rec.start_phase("put")
    try:
        with (
            (put_dir / "stdout.log").open("wb") as f_out,
            (put_dir / "stderr.log").open("wb") as f_err,
        ):
            runner.run(
                "warp-put",
                args,
                RunOpts(
                    env=env,
                    capture_stdout=f_out,
                    capture_stderr=f_err,
                    timeout_s=put_timeout_s,
                    stop_event=stop_event,
                ),
            )
    except KeyboardInterrupt as exc:
        raise _fail_phase(rec, "put", "warp put interrupted") from exc
    except (CommandError, OSError, RuntimeError) as exc:
        raise _fail_phase(rec, "put", f"warp put failed: {exc}") from exc

    benchdata_file = put_dir / "warp-put.csv.zst"
    if not benchdata_file.exists():
        raise _fail_phase(rec, "put", f"benchdata file not found: {benchdata_file}")

    try:
        _run_warp_analyze(
            "put",
            cfg,
            rdir,
            put_dir,
            benchdata_file,
            runner,
            err_stream,
            timeout_s=analyze_timeout_s,
            stop_event=stop_event,
        )
    except WarpError as exc:
        raise _fail_phase(rec, "put", str(exc)) from exc

    try:
        if stop_event is not None and stop_event.is_set():
            raise InterruptedError("warp put interrupted")
        ts_start = now_fn().astimezone(UTC)
        if isinstance(lister, Boto3S3Lister):
            objs = lister.list_all_objects(cfg.bucket, stop_event=stop_event)
        else:
            objs = lister.list_all_objects(cfg.bucket)
        ts_end = now_fn().astimezone(UTC)
        if stop_event is not None and stop_event.is_set():
            raise InterruptedError("warp put interrupted")
    except Exception as exc:
        raise _fail_phase(rec, "put", f"listing bucket failed: {exc}") from exc

    classes: dict[str, int] = {}
    for obj in objs:
        classes[obj.storage_class] = classes.get(obj.storage_class, 0) + 1
    total = len(objs)

    listing_data = {
        "ts_start": format_rfc3339_utc(ts_start),
        "ts_end": format_rfc3339_utc(ts_end),
        "total": total,
        "classes": classes,
    }
    try:
        atomic_write_json(put_dir / "listing.json", listing_data, indent=2)
    except OSError as exc:
        raise _fail_phase(rec, "put", f"failed to write listing.json: {exc}") from exc

    if total != cfg.object_count:
        raise _fail_phase(
            rec,
            "put",
            f"listing object count {total} != expected object_count {cfg.object_count}",
        )

    if stop_event is not None and stop_event.is_set():
        raise _fail_phase(rec, "put", "warp put interrupted")

    try:
        update_manifest(rdir, {"n_observed": total})
    except (OSError, ValueError) as exc:
        raise _fail_phase(rec, "put", f"failed to update manifest with n_observed: {exc}") from exc

    if stop_event is not None and stop_event.is_set():
        raise _fail_phase(rec, "put", "warp put interrupted")
    rec.end_phase("put", "OK")


def run_get(
    cfg: Config,
    run_dir: str | Path,
    runner: Runner,
    rec: Recorder,
    *,
    stderr: TextIO | None = None,
    stop_event: threading.Event | None = None,
) -> None:
    """Execute the warp get phase and analyze benchdata."""
    err_stream = stderr if stderr is not None else sys.stderr
    rdir = Path(run_dir)
    if not (rdir / "manifest.json").exists():
        raise WarpError(f"manifest.json missing in run dir: {rdir}")

    get_dir = rdir / "warp" / "get"
    if get_dir.is_dir() and any(get_dir.iterdir()):
        raise WarpError("warp/get directory already exists and is non-empty")
    get_dir.mkdir(parents=True, exist_ok=True)

    benchdata_prefix = str(get_dir / "warp-get")
    args = build_warp_get_args(cfg, benchdata_prefix)
    env = get_warp_env()
    get_timeout_s = _warp_timeout_s(cfg.get_duration_ns, cfg.get_duration)
    analyze_timeout_s = _analyze_timeout_s(cfg.get_duration_ns, cfg.get_duration)

    rec.start_phase("get")
    try:
        with (
            (get_dir / "stdout.log").open("wb") as f_out,
            (get_dir / "stderr.log").open("wb") as f_err,
        ):
            runner.run(
                "warp-get",
                args,
                RunOpts(
                    env=env,
                    capture_stdout=f_out,
                    capture_stderr=f_err,
                    timeout_s=get_timeout_s,
                    stop_event=stop_event,
                ),
            )
    except KeyboardInterrupt as exc:
        raise _fail_phase(rec, "get", "warp get interrupted") from exc
    except (CommandError, OSError, RuntimeError) as exc:
        raise _fail_phase(rec, "get", f"warp get failed: {exc}") from exc

    benchdata_file = get_dir / "warp-get.csv.zst"
    if not benchdata_file.exists():
        raise _fail_phase(rec, "get", f"benchdata file not found: {benchdata_file}")

    try:
        _run_warp_analyze(
            "get",
            cfg,
            rdir,
            get_dir,
            benchdata_file,
            runner,
            err_stream,
            timeout_s=analyze_timeout_s,
            stop_event=stop_event,
        )
    except WarpError as exc:
        raise _fail_phase(rec, "get", str(exc)) from exc

    if stop_event is not None and stop_event.is_set():
        raise _fail_phase(rec, "get", "warp get interrupted")
    rec.end_phase("get", "OK")
