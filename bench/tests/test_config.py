# SPDX-License-Identifier: LGPL-2.1-or-later
"""Tests for strict JSON decoding, bench.json/lifecycle.json config parsing, and CLI usage."""

from __future__ import annotations

import io
from pathlib import Path

import pytest

from rgw_tiering_bench.cli import run_cli
from rgw_tiering_bench.config import (
    EXIT_USAGE,
    ConfigError,
    load_config,
    parse_config,
    parse_lifecycle_config,
    parse_warp_size_bytes,
)
from rgw_tiering_bench.strict_json import parse_go_duration_ns, parse_strict_json

FIXTURES_DIR = Path(__file__).parent / "fixtures"

VALID_CONFIG_JSON = """{
  "system": "agent",
  "evidence_root": "/var/tmp/rgw-tiering-bench",
  "s3_endpoints": ["http://rgw-1:8080", "http://rgw-2:8080", "http://rgw-3:8080"],
  "s3_region": "default",
  "bucket": "bench-it",
  "target_storage_class": "GLACIER",
  "storage_classes": ["STANDARD", "COLD", "GLACIER"],
  "warp_cmd": ["warp"],
  "warp_version": "v1.6.1",
  "object_size": "4KiB",
  "object_count": 100000,
  "put_concurrent": 64,
  "put_tail_duration": "1s",
  "get_duration": "5m",
  "get_concurrent": 64,
  "list_interval_s": 300,
  "settle_timeout_s": 21600,
  "stall_window_s": 180,
  "resettle_timeout_s": 900,
  "max_container_age_s": 3600,
  "ceph_cmd": ["cephadm", "shell", "--"],
  "docker_cmd": ["docker"],
  "ssh": {"user": "root", "options": ["-o", "BatchMode=yes"]},
  "hosts": [
    {"name": "rgw-1", "address": "rgw-1", "components": ["ingress"]},
    {"name": "rgw-2", "address": "rgw-2", "components": ["ingress"]},
    {"name": "rgw-3", "address": "rgw-3", "components": ["ingress"]},
    {"name": "agent-1", "address": "rgw-1", "components": ["agent", "transitiond"]}
  ],
  "agent_config_in_container": "/etc/rgw-tiering/agent.json",
  "prometheus_url": "http://prom-host:9095",
  "prometheus_step_s": 15,
  "grafana_url": "http://grafana-host:3000",
  "provenance_file": "/root/rgw-tiering/provenance.json"
}"""


def test_valid_config() -> None:
    cfg = parse_config(VALID_CONFIG_JSON)
    assert cfg.evidence_root == "/var/tmp/rgw-tiering-bench"
    assert len(cfg.s3_endpoints) == 3
    assert cfg.s3_endpoints[0] == "http://rgw-1:8080"
    assert cfg.bucket == "bench-it"
    assert cfg.target_storage_class == "GLACIER"
    assert len(cfg.storage_classes) == 3
    assert cfg.object_count == 100000
    assert cfg.put_tail_duration_ns == 1_000_000_000
    assert cfg.get_duration_ns == 5 * 60 * 1_000_000_000
    assert cfg.list_interval_s == 300
    assert cfg.settle_timeout_s == 21600
    assert cfg.stall_window_s == 180
    assert cfg.resettle_timeout_s == 900
    agent_host = cfg.agent_host()
    assert agent_host is not None and agent_host.name == "agent-1"
    trans_host = cfg.transitiond_host()
    assert trans_host is not None and trans_host.name == "agent-1"
    assert len(cfg.ingress_hosts()) == 3


def test_documented_example_bench_json_loads() -> None:
    example_path = Path(__file__).resolve().parents[1] / "compose" / "bench.example.json"
    cfg = load_config(example_path)
    assert cfg.system == "agent"
    assert cfg.storage_classes == ["STANDARD", "COLD"]
    assert cfg.target_storage_class == "COLD"
    assert cfg.warp_version == "v1.6.1"
    assert cfg.agent_host() is not None
    assert cfg.transitiond_host() is not None
    assert len(cfg.ingress_hosts()) == 1


@pytest.mark.parametrize(
    ("name", "body", "err_contains"),
    [
        (
            "unknown field",
            VALID_CONFIG_JSON.replace(
                '"evidence_root"', '"unknown_field": "val", "evidence_root"', 1
            ),
            "unknown field",
        ),
        (
            "null value top level field",
            VALID_CONFIG_JSON.replace('"/var/tmp/rgw-tiering-bench"', "null", 1),
            "null value",
        ),
        (
            "null value in nested object",
            VALID_CONFIG_JSON.replace('"user": "root"', '"user": null', 1),
            "null value",
        ),
        ("trailing token", VALID_CONFIG_JSON + "\n12345", "trailing tokens"),
        (
            "invalid duration syntax",
            VALID_CONFIG_JSON.replace(
                '"put_tail_duration": "1s"', '"put_tail_duration": "invalid_dur"', 1
            ),
            "invalid duration",
        ),
        (
            "endpoint missing scheme",
            VALID_CONFIG_JSON.replace('"http://rgw-1:8080"', '"rgw-1:8080"', 1),
            "must have http:// or https:// scheme",
        ),
        (
            "0 host agent",
            VALID_CONFIG_JSON.replace('["agent", "transitiond"]', '["transitiond"]', 1),
            "at least 1 host must have 'agent' component",
        ),
        (
            "2 host agent",
            VALID_CONFIG_JSON.replace(
                '{"name": "rgw-2", "address": "rgw-2", "components": ["ingress"]}',
                '{"name": "rgw-2", "address": "rgw-2", "components": ["ingress", "agent"]}',
                1,
            ),
            "hosts[1] must have both 'agent' and 'transitiond' or neither "
            "(agent and transitiond run 1:1)",
        ),
        (
            "has deleted field quiet_window_s",
            VALID_CONFIG_JSON.replace(
                '"stall_window_s": 180,', '"quiet_window_s": 900, "stall_window_s": 180,', 1
            ),
            "unknown field",
        ),
        (
            "missing stall_window_s",
            VALID_CONFIG_JSON.replace('"stall_window_s": 180,', "", 1),
            "stall_window_s",
        ),
        (
            "duplicate key",
            VALID_CONFIG_JSON.replace(
                '"object_count": 100000,', '"object_count": 100000, "object_count": 200,', 1
            ),
            "duplicate field",
        ),
        (
            "empty ceph_cmd missing",
            VALID_CONFIG_JSON.replace('"ceph_cmd": ["cephadm", "shell", "--"],', "", 1),
            "ceph_cmd",
        ),
        (
            "duplicate storage_classes",
            VALID_CONFIG_JSON.replace(
                '["STANDARD", "COLD", "GLACIER"]', '["STANDARD", "COLD", "COLD"]', 1
            ),
            "duplicate",
        ),
        (
            "invalid object_size",
            VALID_CONFIG_JSON.replace('"object_size": "4KiB"', '"object_size": "4XYZ"', 1),
            "object_size",
        ),
    ],
)
def test_invalid_configs(name: str, body: str, err_contains: str) -> None:
    with pytest.raises(ConfigError) as exc_info:
        parse_config(body)
    assert exc_info.value.exit_code == EXIT_USAGE
    assert err_contains.lower() in str(exc_info.value).lower(), name


def test_go_json_quirks_and_invalid_utf8() -> None:
    # 1. Scientific notation and float rejected for integer fields (matches Go).
    with pytest.raises(ConfigError, match="integer"):
        parse_config(VALID_CONFIG_JSON.replace('"object_count": 100000', '"object_count": 1e3', 1))
    with pytest.raises(ConfigError, match="integer"):
        parse_config(
            VALID_CONFIG_JSON.replace('"object_count": 100000', '"object_count": 100000.0', 1)
        )
    # 2. NaN / Infinity rejected (matches Go).
    with pytest.raises(ConfigError, match="NaN"):
        parse_config(VALID_CONFIG_JSON.replace('"object_count": 100000', '"object_count": NaN', 1))
    with pytest.raises(ConfigError, match="Infinity"):
        parse_config(
            VALID_CONFIG_JSON.replace('"object_count": 100000', '"object_count": Infinity', 1)
        )
    # 3. Bool rejected as int (matches Go).
    with pytest.raises(ConfigError, match="integer"):
        parse_config(VALID_CONFIG_JSON.replace('"object_count": 100000', '"object_count": true', 1))
    # 4. Wrong-case key rejected as unknown field (stricter than Go, matching ADR 0002).
    with pytest.raises(ConfigError, match="unknown field"):
        parse_config(VALID_CONFIG_JSON.replace('"object_count"', '"OBJECT_COUNT"', 1))
    # 5. Invalid UTF-8 bytes replaced with U+FFFD (matches Go encoding/json).
    raw_invalid_utf8 = VALID_CONFIG_JSON.encode("utf-8").replace(
        b'"bench-it"', b'"bench-\xffit"', 1
    )
    cfg = parse_config(raw_invalid_utf8)
    assert cfg.bucket == "bench-\ufffdit"
    # Direct strict JSON helper rejects duplicate keys.
    with pytest.raises(ValueError, match="duplicate"):
        parse_strict_json('{"a": 1, "a": 2}')


def test_go_config_errors_golden_file() -> None:
    golden_lines = (FIXTURES_DIR / "go_config_errors.txt").read_text(encoding="utf-8").splitlines()
    case_bodies = {
        "unknown_field": VALID_CONFIG_JSON.replace(
            '"evidence_root"', '"unknown_field": "val", "evidence_root"', 1
        ),
        "null_top": VALID_CONFIG_JSON.replace('"/var/tmp/rgw-tiering-bench"', "null", 1),
        "null_nested": VALID_CONFIG_JSON.replace('"user": "root"', '"user": null', 1),
        "trailing_token": VALID_CONFIG_JSON + "\n12345",
        "invalid_duration": VALID_CONFIG_JSON.replace(
            '"put_tail_duration": "1s"', '"put_tail_duration": "invalid_dur"', 1
        ),
        "endpoint_no_scheme": VALID_CONFIG_JSON.replace('"http://rgw-1:8080"', '"rgw-1:8080"', 1),
        "zero_agent": VALID_CONFIG_JSON.replace('["agent", "transitiond"]', '["transitiond"]', 1),
        "pair_mismatch": VALID_CONFIG_JSON.replace(
            '{"name": "rgw-2", "address": "rgw-2", "components": ["ingress"]}',
            '{"name": "rgw-2", "address": "rgw-2", "components": ["ingress", "agent"]}',
            1,
        ),
        "deleted_quiet_window": VALID_CONFIG_JSON.replace(
            '"stall_window_s": 180,', '"quiet_window_s": 900, "stall_window_s": 180,', 1
        ),
        "missing_stall_window": VALID_CONFIG_JSON.replace('"stall_window_s": 180,', "", 1),
        "sci_int_1e3": VALID_CONFIG_JSON.replace(
            '"object_count": 100000', '"object_count": 1e3', 1
        ),
        "bool_as_int": VALID_CONFIG_JSON.replace(
            '"object_count": 100000', '"object_count": true', 1
        ),
        "nan_value": VALID_CONFIG_JSON.replace('"object_count": 100000', '"object_count": NaN', 1),
    }
    assert len(golden_lines) == len(case_bodies)
    for line in golden_lines:
        name, go_err = line.split("\t", 1)
        assert go_err
        with pytest.raises(ConfigError) as exc_info:
            parse_config(case_bodies[name])
        assert exc_info.value.exit_code == EXIT_USAGE


def test_system_selection() -> None:
    cfg = parse_config(VALID_CONFIG_JSON)
    assert cfg.system == "agent"

    with pytest.raises(ConfigError, match="system"):
        parse_config(VALID_CONFIG_JSON.replace('"system": "agent",', "", 1))

    with pytest.raises(ConfigError, match="system"):
        parse_config(VALID_CONFIG_JSON.replace('"system": "agent",', '"system": "lc",', 1))


def test_lifecycle_config_validation(tmp_path: Path) -> None:
    lc_file = tmp_path / "lifecycle.json"
    lc_file.write_text(
        """{
  "Rules": [
    {
      "ID": "rule-1",
      "Status": "Enabled",
      "Filter": {"Prefix": ""},
      "Transitions": [
        {"Days": 1, "StorageClass": "COLD"},
        {"Days": 3, "StorageClass": "GLACIER"}
      ]
    }
  ]
}""",
        encoding="utf-8",
    )
    valid_lc = f"""{{
  "system": "lifecycle",
  "lifecycle_config_file": "{lc_file}",
  "rgw_daemons": ["client.rgw.daemon1"],
  "evidence_root": "/var/tmp/rgw-tiering-bench",
  "s3_endpoints": ["http://rgw-1:8080"],
  "s3_region": "default",
  "bucket": "bench-it",
  "target_storage_class": "GLACIER",
  "storage_classes": ["STANDARD", "COLD", "GLACIER"],
  "warp_cmd": ["warp"],
  "warp_version": "v1.6.1",
  "object_size": "4KiB",
  "object_count": 10000,
  "put_concurrent": 64,
  "put_tail_duration": "1s",
  "get_duration": "5m",
  "get_concurrent": 64,
  "list_interval_s": 10,
  "settle_timeout_s": 3600,
  "stall_window_s": 180,
  "resettle_timeout_s": 900,
  "max_container_age_s": 3600,
  "ceph_cmd": ["cephadm", "shell", "--"],
  "docker_cmd": ["docker"],
  "ssh": {{"user": "root", "options": ["-o", "BatchMode=yes"]}},
  "hosts": [
    {{"name": "rgw-1", "address": "rgw-1", "components": []}}
  ],
  "prometheus_url": "http://prom-host:9095",
  "prometheus_step_s": 15,
  "grafana_url": "http://grafana-host:3000",
  "provenance_file": "/root/rgw-tiering/provenance.json"
}}"""
    cfg = parse_config(valid_lc)
    assert cfg.system == "lifecycle"
    assert cfg.lifecycle is not None
    assert len(cfg.lifecycle.transitions) == 2

    bad_cases = [
        (
            "host has component",
            valid_lc.replace('"components": []', '"components": ["ingress"]', 1),
            "components",
        ),
        (
            "missing lifecycle_config_file",
            valid_lc.replace(f'"lifecycle_config_file": "{lc_file}",', "", 1),
            "lifecycle_config_file",
        ),
        (
            "rgw_daemons empty",
            valid_lc.replace('"rgw_daemons": ["client.rgw.daemon1"]', '"rgw_daemons": []', 1),
            "rgw_daemons",
        ),
        (
            "rgw_daemons duplicate",
            valid_lc.replace(
                '"rgw_daemons": ["client.rgw.daemon1"]',
                '"rgw_daemons": ["client.rgw.daemon1", "client.rgw.daemon1"]',
                1,
            ),
            "duplicate",
        ),
        (
            "agent_config_in_container not empty",
            valid_lc.replace(
                '"hosts":', '"agent_config_in_container": "/etc/agent.json", "hosts":', 1
            ),
            "agent_config_in_container",
        ),
        (
            "target_storage_class not last element",
            valid_lc.replace(
                '"target_storage_class": "GLACIER"', '"target_storage_class": "COLD"', 1
            ),
            "target_storage_class",
        ),
        (
            "host unknown field",
            valid_lc.replace('"components": []', '"extra_host_field": "x"'),
            "unknown field",
        ),
    ]
    for name, body, expected in bad_cases:
        with pytest.raises(ConfigError, match=expected):
            parse_config(body)
        _ = name

    with pytest.raises(ConfigError, match="components must not be omitted"):
        parse_config(
            valid_lc.replace(
                '{"name": "rgw-1", "address": "rgw-1", "components": []}',
                '{"name": "rgw-1", "address": "rgw-1"}',
                1,
            )
        )


def test_agent_rejects_lifecycle_fields() -> None:
    with pytest.raises(ConfigError, match="lifecycle_config_file"):
        parse_config(
            VALID_CONFIG_JSON.replace(
                '"system": "agent",',
                '"system": "agent", "lifecycle_config_file": "/tmp/lc.json",',
                1,
            )
        )
    with pytest.raises(ConfigError, match="rgw_daemons"):
        parse_config(
            VALID_CONFIG_JSON.replace(
                '"system": "agent",',
                '"system": "agent", "rgw_daemons": ["client.rgw.1"],',
                1,
            )
        )


def test_lifecycle_file_validation() -> None:
    classes = ["STANDARD", "COLD", "GLACIER"]
    target = "GLACIER"
    valid_lc = """{
  "Rules": [
    {
      "ID": "rule-valid",
      "Status": "Enabled",
      "Filter": {"Prefix": ""},
      "Transitions": [
        {"Days": 1, "StorageClass": "COLD"},
        {"Days": 3, "StorageClass": "GLACIER"}
      ]
    }
  ]
}"""
    norm = parse_lifecycle_config(valid_lc, classes, target)
    assert norm.id == "rule-valid"
    assert norm.status == "Enabled"
    assert norm.prefix == ""
    assert [(t.days, t.storage_class) for t in norm.transitions] == [
        (1, "COLD"),
        (3, "GLACIER"),
    ]

    bad_cases = [
        (
            "2 rules",
            valid_lc.replace(
                '"Rules": [',
                '"Rules": [{"ID":"r0","Status":"Enabled","Filter":{"Prefix":""},'
                '"Transitions":[{"Days":1,"StorageClass":"GLACIER"}]},',
                1,
            ),
            "1 rule",
        ),
        (
            "status disabled",
            valid_lc.replace('"Status": "Enabled"', '"Status": "Disabled"', 1),
            "status",
        ),
        (
            "prefix not empty",
            valid_lc.replace('{"Prefix": ""}', '{"Prefix": "logs/"}', 1),
            "prefix",
        ),
        (
            "days not strictly increasing",
            valid_lc.replace(
                '{"Days": 3, "StorageClass": "GLACIER"}',
                '{"Days": 1, "StorageClass": "GLACIER"}',
                1,
            ),
            "increase",
        ),
        (
            "class outside storage_classes",
            valid_lc.replace('"StorageClass": "COLD"', '"StorageClass": "DEEP_ARCHIVE"', 1),
            "storage_classes",
        ),
        (
            "class is first element",
            valid_lc.replace('"StorageClass": "COLD"', '"StorageClass": "STANDARD"', 1),
            "first storage class",
        ),
        (
            "last class not target",
            '{"Rules":[{"ID":"r","Status":"Enabled","Filter":{"Prefix":""},'
            '"Transitions":[{"Days":1,"StorageClass":"COLD"}]}]}',
            "target_storage_class",
        ),
        (
            "has Expiration",
            valid_lc.replace('"Transitions":', '"Expiration": {"Days": 30}, "Transitions":', 1),
            "unknown field",
        ),
        (
            "unknown field",
            valid_lc.replace('"ID": "rule-valid"', '"ID": "rule-valid", "ExtraField": 123', 1),
            "unknown field",
        ),
        (
            "null value",
            valid_lc.replace('{"Prefix": ""}', "null", 1),
            "null value",
        ),
    ]
    for name, body, expected in bad_cases:
        with pytest.raises(ConfigError) as exc_info:
            parse_lifecycle_config(body, classes, target)
        assert exc_info.value.exit_code == EXIT_USAGE
        assert expected.lower() in str(exc_info.value).lower(), name


def test_multi_agent_hosts() -> None:
    multi = """{
  "system": "agent",
  "evidence_root": "/var/tmp/rgw-tiering-bench",
  "s3_endpoints": ["http://rgw-1:8080"],
  "s3_region": "default",
  "bucket": "bench-it",
  "target_storage_class": "GLACIER",
  "storage_classes": ["STANDARD", "COLD", "GLACIER"],
  "warp_cmd": ["warp"],
  "warp_version": "v1.6.1",
  "object_size": "4KiB",
  "object_count": 100,
  "put_concurrent": 10,
  "put_tail_duration": "1s",
  "get_duration": "1s",
  "get_concurrent": 10,
  "list_interval_s": 10,
  "settle_timeout_s": 10,
  "stall_window_s": 10,
  "resettle_timeout_s": 10,
  "max_container_age_s": 10,
  "ceph_cmd": ["cephadm", "shell", "--"],
  "docker_cmd": ["docker"],
  "ssh": {"user": "root", "options": []},
  "hosts": [
    {"name": "agent-1", "address": "host-1", "components": ["agent", "transitiond"]},
    {"name": "agent-2", "address": "host-2", "components": ["agent", "transitiond"]},
    {"name": "ingress-1", "address": "host-3", "components": ["ingress"]}
  ],
  "agent_config_in_container": "/etc/rgw-tiering/agent.json",
  "prometheus_step_s": 15,
  "provenance_file": "/root/provenance.json"
}"""
    cfg = parse_config(multi)
    assert [h.name for h in cfg.agent_hosts()] == ["agent-1", "agent-2"]

    pair_msg = (
        "hosts[0] must have both 'agent' and 'transitiond' or neither "
        "(agent and transitiond run 1:1)"
    )
    with pytest.raises(ConfigError, match=r"agent and transitiond run 1:1"):
        parse_config(multi.replace('["agent", "transitiond"]', '["agent"]', 1))
    with pytest.raises(ConfigError) as exc_info:
        parse_config(multi.replace('["agent", "transitiond"]', '["transitiond"]', 1))
    assert pair_msg in str(exc_info.value)

    no_agent = multi.replace(
        '{"name": "agent-1", "address": "host-1", "components": ["agent", "transitiond"]},\n'
        '    {"name": "agent-2", "address": "host-2", "components": ["agent", "transitiond"]},\n'
        "    ",
        "",
        1,
    )
    with pytest.raises(ConfigError, match="at least 1 host must have 'agent' component, found 0"):
        parse_config(no_agent)


def test_durations_sizes_and_load_config(tmp_path: Path) -> None:
    assert parse_go_duration_ns("1s") == 1_000_000_000
    assert parse_go_duration_ns("1m30s") == 90_000_000_000
    assert parse_go_duration_ns("250ms") == 250_000_000
    assert parse_go_duration_ns("1.5s") == 1_500_000_000
    assert parse_go_duration_ns("10µs") == 10_000
    assert parse_go_duration_ns("0") == 0
    with pytest.raises(ValueError):
        parse_go_duration_ns("bad")

    assert parse_warp_size_bytes("4KiB") == 4096
    assert parse_warp_size_bytes("20MiB") == 20 * 1024 * 1024
    assert parse_warp_size_bytes("1024") == 1024
    assert parse_warp_size_bytes("2KB") == 2000
    with pytest.raises(ValueError):
        parse_warp_size_bytes("4XYZ")

    missing = tmp_path / "missing.json"
    with pytest.raises(ConfigError):
        load_config(missing)


def test_cli_usage_and_unregistered_commands() -> None:
    err = io.StringIO()
    assert run_cli([], stderr=err) == EXIT_USAGE
    for cmd in [
        "preflight",
        "warp put",
        "warp get",
        "wait",
        "collect",
        "pack",
        "export",
        "compare",
        "mark",
    ]:
        assert cmd in err.getvalue()

    err2 = io.StringIO()
    assert run_cli(["unknown_command"], stderr=err2) == EXIT_USAGE
    assert "Unknown subcommand" in err2.getvalue()

    # Later-task commands are listed in usage but not registered yet.
    err3 = io.StringIO()
    assert run_cli(["preflight", "--config", "nonexistent.json"], stderr=err3) == EXIT_USAGE


def test_int64_duration_overflow_and_invalid_port() -> None:
    with pytest.raises(ConfigError, match="int64"):
        parse_config(
            VALID_CONFIG_JSON.replace(
                '"object_count": 100000', '"object_count": 9223372036854775808', 1
            )
        )
    with pytest.raises(ConfigError, match="int64"):
        parse_config(
            VALID_CONFIG_JSON.replace(
                '"object_count": 100000', '"object_count": -9223372036854775809', 1
            )
        )
    with pytest.raises(ConfigError, match="overflows int64"):
        parse_config(
            VALID_CONFIG_JSON.replace(
                '"get_duration": "5m"', '"get_duration": "9223372036854775808ns"', 1
            )
        )
    with pytest.raises(ValueError, match="overflow"):
        parse_go_duration_ns("9223372036854775807ns1ns")
    with pytest.raises(ValueError, match="overflow"):
        parse_go_duration_ns("-9223372036854775809ns")
    assert parse_go_duration_ns("9223372036854775807ns") == (1 << 63) - 1
    assert parse_go_duration_ns("-9223372036854775808ns") == -(1 << 63)

    with pytest.raises(ConfigError, match="port"):
        parse_config(VALID_CONFIG_JSON.replace('"http://rgw-1:8080"', '"http://example:bad"', 1))
    with pytest.raises(ConfigError, match="port"):
        parse_config(VALID_CONFIG_JSON.replace('"http://rgw-1:8080"', '"http://example:99999"', 1))


def test_resettle_timeout_must_be_positive() -> None:
    with pytest.raises(ConfigError, match="resettle_timeout_s"):
        parse_config(
            VALID_CONFIG_JSON.replace('"resettle_timeout_s": 900', '"resettle_timeout_s": 0', 1)
        )
    with pytest.raises(ConfigError, match="resettle_timeout_s"):
        parse_config(
            VALID_CONFIG_JSON.replace('"resettle_timeout_s": 900', '"resettle_timeout_s": -1', 1)
        )
