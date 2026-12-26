# SPDX-License-Identifier: LGPL-2.1-or-later
"""Prometheus availability checks and range query collection."""

from __future__ import annotations

import http.client
import importlib.resources
import json
import urllib.error
import urllib.parse
import urllib.request
from dataclasses import dataclass
from datetime import datetime
from pathlib import Path
from typing import Any

from .io_util import atomic_write_bytes, atomic_write_json

_SKIPPED_BYTES = b'{"status": "SKIPPED", "reason": "prometheus disabled"}'


@dataclass(slots=True)
class PromQuery:
    id: str
    expr: str
    unit: str
    description: str
    metrics: list[str]


def load_queries() -> list[PromQuery]:
    """Load the embedded Prometheus query registry and validate metric lists."""
    raw = importlib.resources.files("rgw_tiering_bench").joinpath("queries.json").read_bytes()
    data = json.loads(raw.decode("utf-8"))
    if not isinstance(data, list):
        raise ValueError("queries.json: expected array")
    queries: list[PromQuery] = []
    for idx, item in enumerate(data):
        if not isinstance(item, dict):
            raise ValueError(f"queries.json[{idx}]: expected object")
        qid = str(item.get("id", ""))
        metrics_raw = item.get("metrics")
        if not isinstance(metrics_raw, list) or not metrics_raw:
            raise ValueError(f"query {qid!r} at index {idx} has missing or empty metrics")
        queries.append(
            PromQuery(
                id=qid,
                expr=str(item.get("expr", "")),
                unit=str(item.get("unit", "")),
                description=str(item.get("description", "")),
                metrics=[str(m) for m in metrics_raw],
            )
        )
    return queries


def _http_get_raw(url: str, timeout_s: float) -> tuple[int, bytes, str | None]:
    """Perform an HTTP GET, returning (status_code, body_bytes, read_error)."""
    req = urllib.request.Request(url, method="GET")
    try:
        with urllib.request.urlopen(req, timeout=timeout_s) as resp:
            status = int(resp.status)
            cl_header = resp.getheader("Content-Length")
            expected_len: int | None = None
            if cl_header is not None and cl_header.strip().isdigit():
                expected_len = int(cl_header.strip())
            body = bytearray()
            read_err: str | None = None
            try:
                while True:
                    chunk = resp.read(65536)
                    if not chunk:
                        break
                    body.extend(chunk)
            except http.client.IncompleteRead as exc:
                body.extend(exc.partial)
                read_err = f"failed to read body: incomplete read ({exc})"
            except Exception as exc:
                read_err = f"failed to read body: {exc}"
            if read_err is None and expected_len is not None and len(body) < expected_len:
                read_err = (
                    f"failed to read body: unexpected EOF (got {len(body)} of {expected_len} bytes)"
                )
            return status, bytes(body), read_err
    except urllib.error.HTTPError as exc:
        body_bytes = exc.read()
        return int(exc.code), body_bytes, None


class PromClient:
    """HTTP client for Prometheus availability checks and query_range requests."""

    def __init__(self, base_url: str, *, timeout_s: float = 30.0) -> None:
        self._base_url = base_url.rstrip("/")
        self._timeout_s = timeout_s

    @property
    def base_url(self) -> str:
        return self._base_url

    def check_availability(self, out_dir: str | Path, queries: list[PromQuery]) -> dict[str, Any]:
        """Query /api/v1/status/buildinfo and /api/v1/label/__name__/values."""
        target_dir = Path(out_dir)
        target_dir.mkdir(parents=True, exist_ok=True)
        avail_path = target_dir / "availability.json"
        if avail_path.is_dir():
            raise OSError(f"cannot write {avail_path}: path is a directory")

        if not self._base_url:
            skipped: dict[str, Any] = {"status": "SKIPPED", "reason": "prometheus disabled"}
            atomic_write_json(avail_path, skipped, indent=2)
            return skipped

        # 1. GET /api/v1/status/buildinfo -> save verbatim when a response is received.
        build_status: dict[str, str] = {"status": "OK", "reason": ""}
        build_url = f"{self._base_url}/api/v1/status/buildinfo"
        got_response = False
        build_body = b""
        try:
            code, build_body, read_err = _http_get_raw(build_url, self._timeout_s)
            got_response = True
            reasons: list[str] = []
            if code != 200:
                reasons.append(f"HTTP {code}")
            if read_err is not None:
                reasons.append(read_err)
            elif code == 200 and not build_body:
                reasons.append("empty body")
            if reasons:
                build_status = {"status": "ERROR", "reason": "; ".join(reasons)}
        except Exception as exc:
            build_status = {"status": "ERROR", "reason": str(exc)}

        if got_response:
            build_path = target_dir / "buildinfo.json"
            if build_path.is_dir():
                raise OSError(f"cannot write {build_path}: path is a directory")
            atomic_write_bytes(build_path, build_body)

        # 2. GET /api/v1/label/__name__/values
        label_url = f"{self._base_url}/api/v1/label/__name__/values"
        label_err: str | None = None
        available: set[str] = set()
        try:
            code, label_body, read_err = _http_get_raw(label_url, self._timeout_s)
            if code != 200:
                label_err = f"HTTP {code}"
            elif read_err is not None:
                label_err = read_err
            else:
                decoded = json.loads(label_body.decode("utf-8", errors="replace"))
                if not isinstance(decoded, dict) or not isinstance(decoded.get("data"), list):
                    raise ValueError("unexpected label values payload")
                available = {str(name) for name in decoded["data"]}
        except Exception as exc:
            label_err = (
                f"failed to decode label values JSON: {exc}" if label_err is None else label_err
            )

        query_results: dict[str, dict[str, Any]] = {}
        if label_err is not None:
            for q in queries:
                query_results[q.id] = {
                    "status": "ERROR",
                    "missing": [],
                    "reason": label_err,
                }
        else:
            for q in queries:
                missing = sorted(m for m in q.metrics if m not in available)
                if missing:
                    query_results[q.id] = {
                        "status": "MISSING",
                        "missing": missing,
                        "reason": "",
                    }
                else:
                    query_results[q.id] = {
                        "status": "AVAILABLE",
                        "missing": [],
                        "reason": "",
                    }

        report: dict[str, Any] = {
            "buildinfo": build_status,
            "queries": query_results,
        }
        atomic_write_json(avail_path, report, indent=2)
        return report

    def query_range(
        self, expr: str, start: datetime, end: datetime, step_s: int
    ) -> tuple[bytes, str | None]:
        """Query Prometheus query_range and return (body_bytes, error_message)."""
        if not self._base_url:
            return _SKIPPED_BYTES, None
        params = urllib.parse.urlencode(
            {
                "query": expr,
                "start": str(int(start.timestamp())),
                "end": str(int(end.timestamp())),
                "step": f"{step_s}s",
            }
        )
        url = f"{self._base_url}/api/v1/query_range?{params}"
        try:
            code, body, read_err = _http_get_raw(url, self._timeout_s)
        except Exception as exc:
            return b"", str(exc)
        if read_err is not None:
            return body, read_err
        if code != 200:
            snippet = body.decode("utf-8", errors="replace")
            return body, f"prometheus query_range error HTTP {code}: {snippet}"
        return body, None

    def collect_all(self, out_dir: str | Path, start: datetime, end: datetime, step_s: int) -> None:
        """Query every entry in queries.json and save responses to <id>.json."""
        target_dir = Path(out_dir)
        target_dir.mkdir(parents=True, exist_ok=True)
        for q in load_queries():
            body, err = self.query_range(q.expr, start, end, step_s)
            dest = target_dir / f"{q.id}.json"
            if err is not None:
                payload = json.dumps(
                    {
                        "status": "ERROR",
                        "error": err,
                        "body": body.decode("utf-8", errors="replace"),
                    }
                )
                dest.write_bytes(payload.encode("utf-8"))
            else:
                dest.write_bytes(body)
