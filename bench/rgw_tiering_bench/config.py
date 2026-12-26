# SPDX-License-Identifier: LGPL-2.1-or-later
"""Configuration parsing and strict validation for bench.json and lifecycle.json."""

from __future__ import annotations

import re
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any
from urllib.parse import urlparse

from .strict_json import (
    StrictJSONError,
    check_no_unknown_keys,
    parse_go_duration_ns,
    parse_strict_json,
    require_int,
    require_object,
    require_str,
    require_str_list,
)

EXIT_OK = 0
EXIT_RUNTIME = 1
EXIT_USAGE = 2
EXIT_CONDITION = 3

_WARP_SIZE_RE = re.compile(
    r"^[0-9]+(\.[0-9]+)?\s*(B|KiB|MiB|GiB|TiB|KB|MB|GB|TB|b|kib|mib|gib|tib|kb|mb|gb|tb)?$"
)

_UNIT_MULTIPLIERS: dict[str, int] = {
    "": 1,
    "b": 1,
    "kib": 1024,
    "mib": 1024 * 1024,
    "gib": 1024 * 1024 * 1024,
    "tib": 1024 * 1024 * 1024 * 1024,
    "kb": 1000,
    "mb": 1000 * 1000,
    "gb": 1000 * 1000 * 1000,
    "tb": 1000 * 1000 * 1000 * 1000,
}

_CONFIG_FIELDS = {
    "system",
    "lifecycle_config_file",
    "rgw_daemons",
    "evidence_root",
    "s3_endpoints",
    "s3_region",
    "bucket",
    "target_storage_class",
    "storage_classes",
    "warp_cmd",
    "warp_version",
    "object_size",
    "object_count",
    "put_concurrent",
    "put_tail_duration",
    "get_duration",
    "get_concurrent",
    "list_interval_s",
    "settle_timeout_s",
    "stall_window_s",
    "resettle_timeout_s",
    "max_container_age_s",
    "ceph_cmd",
    "docker_cmd",
    "ssh",
    "hosts",
    "agent_config_in_container",
    "prometheus_url",
    "prometheus_step_s",
    "grafana_url",
    "provenance_file",
}


class ConfigError(Exception):
    """Usage or configuration error corresponding to exit code 2."""

    exit_code: int = EXIT_USAGE


@dataclass(slots=True)
class SSHConfig:
    user: str = ""
    options: list[str] = field(default_factory=list)


@dataclass(slots=True)
class HostConfig:
    name: str = ""
    address: str = ""
    components: list[str] = field(default_factory=list)


@dataclass(slots=True)
class LifecycleTransition:
    days: int
    storage_class: str


@dataclass(slots=True)
class LifecycleConfig:
    id: str
    status: str
    prefix: str
    transitions: list[LifecycleTransition]


@dataclass(slots=True)
class Config:
    system: str
    evidence_root: str
    s3_endpoints: list[str]
    s3_region: str
    bucket: str
    target_storage_class: str
    storage_classes: list[str]
    warp_cmd: list[str]
    warp_version: str
    object_size: str
    object_count: int
    put_concurrent: int
    put_tail_duration: str
    get_duration: str
    get_concurrent: int
    list_interval_s: int
    settle_timeout_s: int
    stall_window_s: int
    resettle_timeout_s: int
    max_container_age_s: int
    ceph_cmd: list[str]
    docker_cmd: list[str]
    ssh: SSHConfig
    hosts: list[HostConfig]
    prometheus_step_s: int
    provenance_file: str
    lifecycle_config_file: str = ""
    rgw_daemons: list[str] = field(default_factory=list)
    agent_config_in_container: str = ""
    prometheus_url: str = ""
    grafana_url: str = ""
    put_tail_duration_ns: int = 0
    get_duration_ns: int = 0
    lifecycle: LifecycleConfig | None = None

    def agent_host(self) -> HostConfig | None:
        for host in self.hosts:
            if "agent" in host.components:
                return host
        return None

    def agent_hosts(self) -> list[HostConfig]:
        return [host for host in self.hosts if "agent" in host.components]

    def transitiond_host(self) -> HostConfig | None:
        for host in self.hosts:
            if "transitiond" in host.components:
                return host
        return None

    def ingress_hosts(self) -> list[HostConfig]:
        return [host for host in self.hosts if "ingress" in host.components]


def _check_http_url(url: str, label: str, *, allow_empty: bool = False) -> None:
    if allow_empty and not url:
        return
    parsed = urlparse(url)
    if parsed.scheme not in ("http", "https") or not parsed.netloc:
        raise ConfigError(
            f"{label} {url!r} is invalid; must have http:// or https:// scheme and host"
        )
    try:
        _ = parsed.port
    except ValueError as exc:
        raise ConfigError(f"{label} {url!r} has invalid port: {exc}") from exc


def _parse_ssh(raw: Any) -> SSHConfig:
    if raw is None:
        return SSHConfig()
    obj = require_object(raw, "ssh")
    check_no_unknown_keys(obj, {"user", "options"}, "ssh")
    user = require_str(obj, "user", default="")
    opts = require_str_list(obj, "options", required=False) or []
    return SSHConfig(user=user, options=opts)


def _parse_hosts(raw: Any) -> list[HostConfig]:
    if raw is None:
        return []
    if not isinstance(raw, list):
        raise StrictJSONError(f"field 'hosts': expected array, got {type(raw).__name__}")
    hosts: list[HostConfig] = []
    for i, item in enumerate(raw):
        hobj = require_object(item, f"hosts[{i}]")
        check_no_unknown_keys(hobj, {"name", "address", "components"}, f"hosts[{i}]")
        comps = require_str_list(hobj, "components", required=True)
        hosts.append(
            HostConfig(
                name=require_str(hobj, "name", default=""),
                address=require_str(hobj, "address", default=""),
                components=comps if comps is not None else [],
            )
        )
    return hosts


def _has_components_key(raw_hosts: Any, idx: int) -> bool:
    return (
        isinstance(raw_hosts, list)
        and isinstance(raw_hosts[idx], dict)
        and ("components" in raw_hosts[idx])
    )


def load_config(path: str | Path) -> Config:
    p = Path(path)
    try:
        data = p.read_bytes()
    except OSError as exc:
        raise ConfigError(f"failed to read config file {str(p)!r}: {exc}") from exc
    return parse_config(data)


def parse_config(data: bytes | str) -> Config:
    try:
        raw = parse_strict_json(data, reject_null=True)
        obj = require_object(raw, "config")
        check_no_unknown_keys(obj, _CONFIG_FIELDS)
        ssh_cfg = _parse_ssh(obj.get("ssh"))
        raw_hosts = obj.get("hosts")
        hosts = _parse_hosts(raw_hosts)
        ceph_cmd = require_str_list(obj, "ceph_cmd", required=True)
        docker_cmd = require_str_list(obj, "docker_cmd", required=False) or []
        s3_endpoints = require_str_list(obj, "s3_endpoints", required=False) or []
        storage_classes = require_str_list(obj, "storage_classes", required=False) or []
        warp_cmd = require_str_list(obj, "warp_cmd", required=False) or []
        rgw_daemons = require_str_list(obj, "rgw_daemons", required=False) or []
        cfg = Config(
            system=require_str(obj, "system", default=""),
            lifecycle_config_file=require_str(obj, "lifecycle_config_file", default=""),
            rgw_daemons=rgw_daemons,
            evidence_root=require_str(obj, "evidence_root", default=""),
            s3_endpoints=s3_endpoints,
            s3_region=require_str(obj, "s3_region", default=""),
            bucket=require_str(obj, "bucket", default=""),
            target_storage_class=require_str(obj, "target_storage_class", default=""),
            storage_classes=storage_classes,
            warp_cmd=warp_cmd,
            warp_version=require_str(obj, "warp_version", default=""),
            object_size=require_str(obj, "object_size", default=""),
            object_count=require_int(obj, "object_count", default=0),
            put_concurrent=require_int(obj, "put_concurrent", default=0),
            put_tail_duration=require_str(obj, "put_tail_duration", default=""),
            get_duration=require_str(obj, "get_duration", default=""),
            get_concurrent=require_int(obj, "get_concurrent", default=0),
            list_interval_s=require_int(obj, "list_interval_s", default=0),
            settle_timeout_s=require_int(obj, "settle_timeout_s", default=0),
            stall_window_s=require_int(obj, "stall_window_s", default=0),
            resettle_timeout_s=require_int(obj, "resettle_timeout_s", default=0),
            max_container_age_s=require_int(obj, "max_container_age_s", default=0),
            ceph_cmd=ceph_cmd if ceph_cmd is not None else [],
            docker_cmd=docker_cmd,
            ssh=ssh_cfg,
            hosts=hosts,
            agent_config_in_container=require_str(obj, "agent_config_in_container", default=""),
            prometheus_url=require_str(obj, "prometheus_url", default=""),
            prometheus_step_s=require_int(obj, "prometheus_step_s", default=0),
            grafana_url=require_str(obj, "grafana_url", default=""),
            provenance_file=require_str(obj, "provenance_file", default=""),
        )
    except StrictJSONError as exc:
        raise ConfigError(str(exc)) from exc

    _validate_config(cfg, ceph_cmd_present=ceph_cmd is not None, raw_hosts=raw_hosts)
    return cfg


def _validate_positive(val: int, name: str) -> None:
    if val <= 0:
        raise ConfigError(f"{name} must be > 0, got {val}")


def _validate_agent_hosts(cfg: Config) -> None:
    if cfg.lifecycle_config_file.strip():
        raise ConfigError("lifecycle_config_file must be empty or omitted for system 'agent'")
    if cfg.rgw_daemons:
        raise ConfigError("rgw_daemons must be empty or omitted for system 'agent'")
    if cfg.target_storage_class not in cfg.storage_classes:
        raise ConfigError(
            f"storage_classes must contain target_storage_class {cfg.target_storage_class!r}"
        )

    allowed = {"ingress", "agent", "transitiond"}
    agent_count = 0
    ingress_count = 0
    for i, host in enumerate(cfg.hosts):
        if not host.name.strip():
            raise ConfigError(f"hosts[{i}].name must not be empty")
        if not host.address.strip():
            raise ConfigError(f"hosts[{i}].address must not be empty")
        if not host.components:
            raise ConfigError(f"hosts[{i}].components must not be empty")
        for comp in host.components:
            if comp not in allowed:
                raise ConfigError(
                    f"hosts[{i}] has unknown component {comp!r} "
                    "(allowed: ingress, agent, transitiond)"
                )
            if comp == "agent":
                agent_count += 1
            elif comp == "ingress":
                ingress_count += 1

    if agent_count < 1:
        raise ConfigError(f"at least 1 host must have 'agent' component, found {agent_count}")
    for i, host in enumerate(cfg.hosts):
        has_agent = "agent" in host.components
        has_trans = "transitiond" in host.components
        if has_agent != has_trans:
            raise ConfigError(
                f"hosts[{i}] must have both 'agent' and 'transitiond' or neither "
                "(agent and transitiond run 1:1)"
            )
    if ingress_count < 1:
        raise ConfigError(f"at least 1 host must have 'ingress' component, found {ingress_count}")
    if not cfg.agent_config_in_container.strip():
        raise ConfigError("agent_config_in_container must not be empty")


def _validate_lifecycle_hosts(cfg: Config, raw_hosts: Any) -> None:
    if not cfg.lifecycle_config_file.strip():
        raise ConfigError("lifecycle_config_file must be specified for system 'lifecycle'")
    if not cfg.rgw_daemons:
        raise ConfigError("rgw_daemons must contain at least one daemon for system 'lifecycle'")
    seen_daemons: set[str] = set()
    for i, daemon in enumerate(cfg.rgw_daemons):
        trimmed = daemon.strip()
        if not trimmed:
            raise ConfigError(f"rgw_daemons[{i}] must not be empty")
        if trimmed in seen_daemons:
            raise ConfigError(f"rgw_daemons contains duplicate daemon {trimmed!r}")
        seen_daemons.add(trimmed)

    if cfg.target_storage_class != cfg.storage_classes[-1]:
        raise ConfigError(
            f"target_storage_class {cfg.target_storage_class!r} must be the last element of "
            f"storage_classes {cfg.storage_classes} for system 'lifecycle'"
        )
    for i, host in enumerate(cfg.hosts):
        if not host.name.strip():
            raise ConfigError(f"hosts[{i}].name must not be empty")
        if not host.address.strip():
            raise ConfigError(f"hosts[{i}].address must not be empty")
        if not _has_components_key(raw_hosts, i):
            raise ConfigError(f"hosts[{i}].components must not be omitted, must be empty array []")
        if host.components:
            raise ConfigError(
                f"hosts[{i}].components must be empty array [] for system 'lifecycle', "
                f"got {host.components}"
            )
    if cfg.agent_config_in_container.strip():
        raise ConfigError(
            "agent_config_in_container must be empty or omitted for system 'lifecycle'"
        )

    lc_path = Path(cfg.lifecycle_config_file)
    try:
        lc_bytes = lc_path.read_bytes()
    except OSError as exc:
        raise ConfigError(
            f"failed to read lifecycle_config_file {cfg.lifecycle_config_file!r}: {exc}"
        ) from exc
    try:
        cfg.lifecycle = parse_lifecycle_config(
            lc_bytes, cfg.storage_classes, cfg.target_storage_class
        )
    except ConfigError as exc:
        raise ConfigError(
            f"invalid lifecycle configuration in {cfg.lifecycle_config_file!r}: {exc}"
        ) from exc


def _validate_config(cfg: Config, *, ceph_cmd_present: bool, raw_hosts: Any) -> None:
    if not cfg.system:
        raise ConfigError('missing required field \'system\': must be "agent" or "lifecycle"')
    if cfg.system not in ("agent", "lifecycle"):
        raise ConfigError(f'invalid \'system\' {cfg.system!r}: must be "agent" or "lifecycle"')
    if not cfg.evidence_root.strip():
        raise ConfigError("evidence_root must not be empty")
    if not cfg.s3_endpoints:
        raise ConfigError("s3_endpoints must contain at least one endpoint")
    for i, ep in enumerate(cfg.s3_endpoints):
        _check_http_url(ep, f"s3_endpoints[{i}]")
    if not cfg.s3_region.strip():
        raise ConfigError("s3_region must not be empty")
    if not cfg.bucket.strip():
        raise ConfigError("bucket must not be empty")
    if not cfg.target_storage_class.strip():
        raise ConfigError("target_storage_class must not be empty")
    if not cfg.storage_classes:
        raise ConfigError("storage_classes must not be empty")
    seen_sc: set[str] = set()
    for sc in cfg.storage_classes:
        if sc in seen_sc:
            raise ConfigError(f"storage_classes contains duplicate class {sc!r}")
        seen_sc.add(sc)
    if not cfg.warp_cmd:
        raise ConfigError("warp_cmd must not be empty")
    if not cfg.warp_version.strip():
        raise ConfigError("warp_version must not be empty")
    if not _WARP_SIZE_RE.match(cfg.object_size.strip()):
        raise ConfigError(f"object_size {cfg.object_size!r} is invalid warp size syntax")

    _validate_positive(cfg.object_count, "object_count")
    _validate_positive(cfg.put_concurrent, "put_concurrent")
    try:
        put_tail = parse_go_duration_ns(cfg.put_tail_duration)
    except ValueError as exc:
        raise ConfigError(
            f"put_tail_duration {cfg.put_tail_duration!r} is invalid duration or <= 0: {exc}"
        ) from exc
    if put_tail <= 0:
        raise ConfigError(
            f"put_tail_duration {cfg.put_tail_duration!r} is invalid duration or <= 0"
        )
    cfg.put_tail_duration_ns = put_tail

    try:
        get_dur = parse_go_duration_ns(cfg.get_duration)
    except ValueError as exc:
        raise ConfigError(
            f"get_duration {cfg.get_duration!r} is invalid duration or <= 0: {exc}"
        ) from exc
    if get_dur <= 0:
        raise ConfigError(f"get_duration {cfg.get_duration!r} is invalid duration or <= 0")
    cfg.get_duration_ns = get_dur

    _validate_positive(cfg.get_concurrent, "get_concurrent")
    _validate_positive(cfg.list_interval_s, "list_interval_s")
    _validate_positive(cfg.settle_timeout_s, "settle_timeout_s")
    _validate_positive(cfg.stall_window_s, "stall_window_s")
    _validate_positive(cfg.resettle_timeout_s, "resettle_timeout_s")
    _validate_positive(cfg.max_container_age_s, "max_container_age_s")

    if not ceph_cmd_present:
        raise ConfigError("ceph_cmd must be specified as an array")
    if not cfg.docker_cmd:
        raise ConfigError("docker_cmd must not be empty")
    if not cfg.ssh.user.strip():
        raise ConfigError("ssh.user must not be empty")
    if not cfg.hosts:
        raise ConfigError("hosts must contain at least one host")

    if cfg.system == "agent":
        _validate_agent_hosts(cfg)
    else:
        _validate_lifecycle_hosts(cfg, raw_hosts)

    _check_http_url(cfg.prometheus_url, "prometheus_url", allow_empty=True)
    _validate_positive(cfg.prometheus_step_s, "prometheus_step_s")
    if not cfg.provenance_file.strip():
        raise ConfigError("provenance_file must not be empty")


def parse_lifecycle_config(
    data: bytes | str, storage_classes: list[str], target_storage_class: str
) -> LifecycleConfig:
    """Parse and strictly validate an AWS S3 LifecycleConfiguration JSON document."""
    try:
        raw = parse_strict_json(data, reject_null=True)
        root = require_object(raw, "lifecycle")
        check_no_unknown_keys(root, {"Rules"})
        raw_rules = root.get("Rules")
        if raw_rules is None:
            raw_rules = []
        if not isinstance(raw_rules, list):
            raise StrictJSONError("field 'Rules': expected array")
        if len(raw_rules) != 1:
            raise ConfigError(f"Rules must contain exactly 1 rule, got {len(raw_rules)}")

        rule_obj = require_object(raw_rules[0], "Rules[0]")
        check_no_unknown_keys(rule_obj, {"ID", "Status", "Filter", "Transitions"}, "Rules[0]")
        rule_id = require_str(rule_obj, "ID", default="")
        status = require_str(rule_obj, "Status", default="")
        if not rule_id.strip():
            raise ConfigError("Rule.ID must not be empty")
        if status != "Enabled":
            raise ConfigError(f'Rule.Status must be "Enabled", got {status!r}')

        raw_filter = rule_obj.get("Filter")
        if not isinstance(raw_filter, dict):
            raise ConfigError('Rule.Filter must be exactly {"Prefix": ""}')
        check_no_unknown_keys(raw_filter, {"Prefix"}, "Rules[0].Filter")
        if "Prefix" not in raw_filter:
            raise ConfigError('Rule.Filter must be exactly {"Prefix": ""}')
        prefix = require_str(raw_filter, "Prefix")
        if prefix != "":
            raise ConfigError('Rule.Filter must be exactly {"Prefix": ""}')

        raw_trans = rule_obj.get("Transitions")
        if not isinstance(raw_trans, list) or not raw_trans:
            raise ConfigError("Transitions must contain at least 1 transition")
        if not storage_classes:
            raise ConfigError("storage_classes must not be empty")

        class_index = {sc: idx for idx, sc in enumerate(storage_classes)}
        seen_classes: set[str] = set()
        transitions: list[LifecycleTransition] = []
        prev_days = 0
        prev_idx = -1

        for i, item in enumerate(raw_trans):
            tobj = require_object(item, f"Transitions[{i}]")
            check_no_unknown_keys(tobj, {"Days", "StorageClass"}, f"Transitions[{i}]")
            if "Days" not in tobj:
                raise ConfigError(f"Transitions[{i}].Days is required")
            days = require_int(tobj, "Days")
            if days < 1:
                raise ConfigError(f"Transitions[{i}].Days must be integer >= 1, got {days}")
            if i > 0 and days <= prev_days:
                raise ConfigError(
                    f"Transitions[{i}].Days must strictly increase, got {days} <= {prev_days}"
                )
            if "StorageClass" not in tobj:
                raise ConfigError(f"Transitions[{i}].StorageClass is required")
            sc = require_str(tobj, "StorageClass")
            if sc not in class_index:
                raise ConfigError(
                    f"Transitions[{i}].StorageClass {sc!r} is not in storage_classes "
                    f"{storage_classes}"
                )
            idx = class_index[sc]
            if idx == 0:
                raise ConfigError(
                    f"Transitions[{i}].StorageClass {sc!r} cannot be the first storage class "
                    f"{storage_classes[0]!r}"
                )
            if sc in seen_classes:
                raise ConfigError(f"Transitions[{i}].StorageClass {sc!r} is duplicate")
            if i > 0 and idx <= prev_idx:
                raise ConfigError(
                    f"Transitions[{i}].StorageClass {sc!r} must appear in strictly increasing "
                    "order of storage_classes"
                )
            seen_classes.add(sc)
            prev_days = days
            prev_idx = idx
            transitions.append(LifecycleTransition(days=days, storage_class=sc))

        if transitions[-1].storage_class != target_storage_class:
            raise ConfigError(
                f"last transition StorageClass {transitions[-1].storage_class!r} must equal "
                f"target_storage_class {target_storage_class!r}"
            )
        return LifecycleConfig(id=rule_id, status=status, prefix=prefix, transitions=transitions)
    except StrictJSONError as exc:
        raise ConfigError(str(exc)) from exc


def parse_warp_size_bytes(text: str) -> int:
    """Parse a warp size string such as '4KiB', '20MiB' or '1024' into bytes."""
    s = text.strip()
    if not _WARP_SIZE_RE.match(s):
        raise ValueError(f"invalid size format: {text!r}")
    num_str = s
    unit = ""
    for i, ch in enumerate(s):
        if (ch < "0" or ch > "9") and ch != ".":
            num_str = s[:i].strip()
            unit = s[i:].strip()
            break
    mult = _UNIT_MULTIPLIERS.get(unit.lower())
    if mult is None:
        raise ValueError(f"unknown unit {unit!r}")
    return int(float(num_str) * mult)
