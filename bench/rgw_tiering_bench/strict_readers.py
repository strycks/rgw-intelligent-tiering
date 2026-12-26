# SPDX-License-Identifier: LGPL-2.1-or-later
"""Strict JSON/version readers for docker inspect, ceph versions, warp, and Prometheus."""

from __future__ import annotations

import json
import re
from typing import Any


def _whole_version_pattern(expected: str) -> re.Pattern[str]:
    # Require non-version-token boundaries so 21.2.20 does not match 21.2.2
    # and v1.6.10 does not match v1.6.1.
    return re.compile(rf"(?<![0-9A-Za-z.]){re.escape(expected)}(?![0-9A-Za-z.])")


def parse_ceph_versions_strict(raw_json: bytes, expected_version: str) -> None:
    """Validate ceph versions JSON shape, integer counts, and whole version matches."""
    try:
        ver_map = json.loads(raw_json.decode("utf-8", errors="replace"))
    except ValueError as exc:
        raise ValueError(f"failed to parse ceph versions json: {exc}") from exc
    if not isinstance(ver_map, dict):
        raise ValueError("failed to parse ceph versions json: expected object")
    overall = ver_map.get("overall")
    if not isinstance(overall, dict) or not overall:
        raise ValueError("ceph versions json missing or empty 'overall' map")
    pattern = _whole_version_pattern(expected_version)
    for daemon_type, versions in ver_map.items():
        if not isinstance(versions, dict):
            raise ValueError(
                f"ceph versions section {daemon_type!r} must be an object, "
                f"got {type(versions).__name__}"
            )
        for ver_str, count in versions.items():
            if type(count) is not int:
                raise ValueError(
                    f"ceph versions count for {daemon_type}.{ver_str!r} must be integer, "
                    f"got {type(count).__name__}"
                )
            if pattern.search(str(ver_str)) is None:
                raise ValueError(
                    f"ceph daemon {daemon_type} has unexpected version {ver_str!r} "
                    f"(expected {expected_version})"
                )


def check_warp_version_strict(version_output: str, expected_version: str) -> None:
    """Verify warp --version output contains expected_version as a whole version token."""
    pattern = _whole_version_pattern(expected_version)
    if pattern.search(version_output) is None:
        raise ValueError(
            f"warp version mismatch: expected {expected_version!r}, got {version_output.strip()!r}"
        )


def parse_docker_inspect_strict(
    raw: bytes, *, allow_single_object: bool = False
) -> tuple[dict[str, Any], str, bool, int]:
    """Parse docker inspect JSON and strictly check Id, State.Running (bool), RestartCount (int).

    Returns (container_obj, container_id, running, restart_count).
    """
    try:
        parsed = json.loads(raw.decode("utf-8", errors="replace"))
    except ValueError as exc:
        raise ValueError(f"invalid docker inspect JSON: {exc}") from exc

    obj: Any
    if isinstance(parsed, list):
        if not parsed:
            raise ValueError("docker inspect returned an empty array")
        obj = parsed[0]
    elif allow_single_object and isinstance(parsed, dict):
        obj = parsed
    else:
        raise ValueError(f"docker inspect expected array, got {type(parsed).__name__}")

    if not isinstance(obj, dict):
        raise ValueError(f"docker inspect entry must be an object, got {type(obj).__name__}")

    cid = obj.get("Id")
    if not isinstance(cid, str):
        raise ValueError(f"docker inspect field 'Id' must be string, got {type(cid).__name__}")

    state = obj.get("State")
    if not isinstance(state, dict):
        raise ValueError(f"docker inspect field 'State' must be object, got {type(state).__name__}")

    running = state.get("Running")
    if type(running) is not bool:
        raise ValueError(
            f"docker inspect field 'State.Running' must be bool, got {type(running).__name__}"
        )

    restarts = obj.get("RestartCount")
    if type(restarts) is not int:
        raise ValueError(
            f"docker inspect field 'RestartCount' must be integer, got {type(restarts).__name__}"
        )

    started_at = state.get("StartedAt")
    if not isinstance(started_at, str):
        raise ValueError(
            "docker inspect field 'State.StartedAt' must be string, "
            f"got {type(started_at).__name__}"
        )

    host_cfg = obj.get("HostConfig")
    if not isinstance(host_cfg, dict):
        raise ValueError(
            f"docker inspect field 'HostConfig' must be object, got {type(host_cfg).__name__}"
        )
    if "LogConfig" in host_cfg and host_cfg["LogConfig"] is not None:
        log_cfg = host_cfg["LogConfig"]
        if not isinstance(log_cfg, dict):
            raise ValueError(
                "docker inspect field 'HostConfig.LogConfig' must be object, "
                f"got {type(log_cfg).__name__}"
            )
        if (
            "Config" in log_cfg
            and log_cfg["Config"] is not None
            and not isinstance(log_cfg["Config"], dict)
        ):
            raise ValueError(
                "docker inspect field 'HostConfig.LogConfig.Config' must be object, "
                f"got {type(log_cfg['Config']).__name__}"
            )

    return obj, cid, running, restarts


def parse_prom_query_response_strict(body: bytes) -> tuple[str, str, list[Any]]:
    """Parse a Prometheus query_range JSON body strictly.

    Returns (status, reason, result_list) where status is 'OK', 'EMPTY', or 'ERROR'.
    """
    try:
        parsed = json.loads(body.decode("utf-8", errors="replace"))
    except ValueError as exc:
        return "ERROR", f"parse error: {exc}", []
    if not isinstance(parsed, dict):
        return "ERROR", "expected JSON object", []
    status = parsed.get("status")
    if status != "success":
        reason = str(parsed.get("error") or f"status {status!r}")
        return "ERROR", reason, []
    data = parsed.get("data")
    if not isinstance(data, dict):
        return "ERROR", f"field 'data' must be object, got {type(data).__name__}", []
    result_type = data.get("resultType")
    if not isinstance(result_type, str):
        return (
            "ERROR",
            f"field 'data.resultType' must be string, got {type(result_type).__name__}",
            [],
        )
    results = data.get("result")
    if not isinstance(results, list):
        return "ERROR", f"field 'data.result' must be array, got {type(results).__name__}", []
    for idx, item in enumerate(results):
        if not isinstance(item, dict):
            return (
                "ERROR",
                f"field 'data.result[{idx}]' must be object, got {type(item).__name__}",
                [],
            )
    return ("EMPTY" if not results else "OK"), "", results
