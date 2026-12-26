# SPDX-License-Identifier: LGPL-2.1-or-later
"""Command-line compatibility with the Go agent, without connecting to Ceph."""

import json
import os
from pathlib import Path
import subprocess

import pytest


@pytest.fixture(scope="session")
def agent_bin():
    root = Path(__file__).resolve().parents[1]
    binary = Path(os.environ.get("AGENT_BIN", root / "build-debug/agent/rgw-tiering-agent"))
    if not binary.is_file():
        pytest.skip("Build rgw-tiering-agent with librados or set AGENT_BIN")
    return binary.resolve()


def check(binary, args, status, out="", err=""):
    def invoke(program):
        result = subprocess.run([program, *args], text=True, capture_output=True, timeout=10)
        return result.returncode, result.stdout, result.stderr

    expected = status, out, err
    assert invoke(binary) == expected
    if reference := os.environ.get("GO_AGENT_BIN"):
        assert invoke(reference) == expected


USAGE = (
    """Usage: rgw-tiering-agent <run|once|eval|inspect|reconcile|mode> --config <path> [flags]"""
)
KEY = "--bucket-instance b --key-hex 6b"
REQUIRED = "--bucket-instance and --key-hex flags are required"
DAY = "--day-seconds must be between 1 and 86400"
CONFIG = "--config flag is required"
HELP = {
    "run": "  -config string\n    \tpath to config JSON\n",
    "mode get": "  -config string\n    \tpath to config JSON\n",
    "mode set": (
        "  -config string\n    \tpath to config JSON\n"
        "  -day-seconds int\n    \tday seconds value (1..86400)\n"
    ),
    "once": (
        "  -config string\n    \tpath to config JSON\n"
        "  -day int\n    \tfilter OID day (default -1)\n"
        "  -include-open-day\n    \tinclude open day in scan\n"
    ),
    "reconcile": (
        "  -config string\n    \tpath to config JSON\n"
        "  -dry-run\n    \tdry run without inserting hints\n"
    ),
    "eval": (
        "  -bucket-instance string\n    \tbucket instance\n"
        "  -config string\n    \tpath to config JSON\n"
        "  -key-hex string\n    \tkey hex\n"
        "  -tenant string\n    \tbucket tenant\n"
    ),
}
HELP["inspect"] = HELP["eval"]


@pytest.mark.parametrize(
    "args,message",
    [
        ("", "Usage: rgw-tiering-agent <subcommand> --config <path> [flags]"),
        ("bad", "Unknown subcommand: bad"),
        ("mode", "Usage: rgw-tiering-agent mode <get|set> --config <path> [--day-seconds N]"),
        ("mode bad", "unknown mode action: bad"),
        *[
            (f"mode set {flag}", DAY)
            for flag in (
                "",
                "--day-seconds 0",
                "--day-seconds 86401",
                "--day-seconds=-1 --config missing",
            )
        ],
        *[
            (cmd, CONFIG)
            for cmd in (
                "run",
                "once",
                "reconcile",
                "mode get",
                "mode set --day-seconds 1",
                "mode set -day-seconds=86_400",
                f"eval {KEY}",
                f"inspect {KEY}",
            )
        ],
        *[
            (f"{cmd} {args}", msg)
            for cmd in ("eval", "inspect")
            for args, msg in (
                ("", REQUIRED),
                ("--key-hex 61", REQUIRED),
                ("--bucket-instance b", REQUIRED),
                (
                    "--bucket-instance b --key-hex 1",
                    "invalid key-hex: encoding/hex: odd length hex string",
                ),
                (
                    "--bucket-instance b --key-hex 0z",
                    "invalid key-hex: encoding/hex: invalid byte: U+007A 'z'",
                ),
            )
        ],
    ],
)
def test_usage(agent_bin, args, message):
    check(agent_bin, args.split(), 2, err=message + "\n")


@pytest.mark.parametrize("arg", ["-h", "--help", "help"])
def test_help(agent_bin, arg):
    check(agent_bin, [arg], 0, err=USAGE + "\n")


@pytest.mark.parametrize("cmd", HELP)
@pytest.mark.parametrize(
    "flag,diagnostic",
    [
        ("--help", ""),
        ("--bogus", "flag provided but not defined: -bogus\n"),
        ("---bad", "bad flag syntax: ---bad\n"),
        ("--config", "flag needs an argument: -config\n"),
    ],
)
def test_flag_usage(agent_bin, cmd, flag, diagnostic):
    check(agent_bin, [*cmd.split(), flag], 2, err=f"{diagnostic}Usage of {cmd}:\n{HELP[cmd]}")


@pytest.mark.parametrize(
    "cmd,flag,error",
    [
        ("once", "day=x", 'invalid value "x" for flag -day: parse error'),
        (
            "once",
            "day=9223372036854775808",
            'invalid value "9223372036854775808" for flag -day: value out of range',
        ),
        ("mode set", "day-seconds=1s", 'invalid value "1s" for flag -day-seconds: parse error'),
        (
            "once",
            "include-open-day=x",
            'invalid boolean value "x" for -include-open-day: parse error',
        ),
        ("reconcile", "dry-run=x", 'invalid boolean value "x" for -dry-run: parse error'),
    ],
)
def test_bad_flag_value(agent_bin, cmd, flag, error):
    check(agent_bin, [*cmd.split(), "--" + flag], 2, err=f"{error}\nUsage of {cmd}:\n{HELP[cmd]}")


def startup_error(message, step="config_parse"):
    line = json.dumps(
        dict(error="config validation error: " + message, event="startup_error", step=step),
        separators=(",", ":"),
    )
    return line.replace("<", r"\u003c").replace(">", r"\u003e").replace("&", r"\u0026") + "\n"


@pytest.mark.parametrize("cmd", HELP)
def test_missing_config_file(agent_bin, tmp_path, cmd):
    path = tmp_path / "absent"
    extra = KEY.split() if cmd in ("inspect", "eval") else []
    if cmd == "mode set":
        extra = ["--day-seconds", "60"]
    check(
        agent_bin,
        [*cmd.split(), *extra, "--config", path],
        2,
        startup_error(f'cannot open config file "{path}": open {path}: no such file or directory'),
    )


def base_config():
    return dict(
        ceph_conf="/dev/null",
        keyring_path="/dev/null",
        ceph_identity="client.test",
        state_pool="state",
        schedule_pool="schedule",
        counter_pool="counter",
        control_pool="control",
        ingress_ids_file="/dev/null",
        transition_socket="/socket",
        policy={
            "ewma_alpha": 0.5,
            "defer_days": 1,
            "max_eval_horizon_days": 30,
            "tiers": [
                {"storage_class": "STANDARD", "min_score": 1},
                {"storage_class": "COLD", "min_score": 0},
            ],
        },
    )


# Each row changes fields of the valid example, or supplies the entire document as text.
CASES = json.loads((Path(__file__).parent / "agent_config_errors.json").read_text())


@pytest.mark.parametrize("change,error", CASES)
def test_config_error(agent_bin, tmp_path, change, error):
    path = tmp_path / "config"
    if isinstance(change, str):
        path.write_text(change)
    else:
        config = base_config()
        for field, value in change.items():
            target = config
            parts = field.split(".")
            for part in parts[:-1]:
                target = target[int(part) if part.isdigit() else part]
            target[parts[-1]] = value
        path.write_text(json.dumps(config))
    check(agent_bin, ["run", "--config", path], 2, startup_error(error))


def test_unreadable_config(agent_bin, tmp_path):
    check(
        agent_bin,
        ["run", "--config", tmp_path],
        2,
        startup_error(f"failed to read config: read {tmp_path}: is a directory"),
    )


@pytest.mark.parametrize("cmd", ["once", "reconcile"])
def test_flag_diagnostic_quotes_special_characters(agent_bin, cmd):
    value = 'a"b'
    if cmd == "once":
        flag = "day"
        message = r'invalid value "a\"b" for flag -day: parse error'
    else:
        flag = "dry-run"
        message = r'invalid boolean value "a\"b" for -dry-run: parse error'
    check(agent_bin, [cmd, f"--{flag}={value}"], 2, err=f"{message}\nUsage of {cmd}:\n{HELP[cmd]}")
