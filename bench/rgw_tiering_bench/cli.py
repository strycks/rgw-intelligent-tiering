# SPDX-License-Identifier: LGPL-2.1-or-later
"""Command-line interface for rgw-tiering-bench."""

from __future__ import annotations

import argparse
import contextlib
import json
import signal
import sys
import threading
from collections.abc import Callable, Iterator, Sequence
from pathlib import Path
from typing import Any, TextIO

from .collect import CollectError, run_collect
from .compare import run_compare
from .config import (
    EXIT_CONDITION,
    EXIT_OK,
    EXIT_RUNTIME,
    EXIT_USAGE,
    Config,
    ConfigError,
    load_config,
)
from .export import ExportError, export_run
from .pack import PackError, pack_run
from .phases import Recorder
from .preflight import (
    PreflightError,
    generate_run_id,
    run_preflight_command_error_wrap,
)
from .runner import Runner
from .wait import DefaultListingSampler, WaitConditionError, WaitRuntimeError, run_wait
from .warp import Boto3S3Lister, WarpError, get_s3_credentials, run_get, run_put

USAGE = """\
Usage: rgw-tiering-bench <subcommand> [flags]

Subcommands:
  preflight    Run preflight verification and initialize run directory
  warp put     Execute warp put benchmark phase
  warp get     Execute warp get benchmark phase
  wait         Wait for settle or resettle phase (--phase settle|resettle)
  collect      Collect container logs, inspect details, and Prometheus data
  pack         Perform secret scan and package evidence archive
  export       Export evidence to graphs CSV files
  compare      Compare two exported evidence directories
  mark         Record a manual mark event in phases.jsonl
"""

Handler = Callable[[list[str], TextIO, TextIO], int]


class _ArgParser(argparse.ArgumentParser):
    def __init__(self, err: TextIO, prog: str) -> None:
        super().__init__(prog=prog, add_help=False, allow_abbrev=False)
        self._err = err

    def error(self, message: str) -> None:  # type: ignore[override]
        raise ValueError(message)


def _run_mark(
    args: list[str],
    _out: TextIO,
    err: TextIO,
    *,
    stop_event: threading.Event | None = None,
) -> int:
    parser = _ArgParser(err, "rgw-tiering-bench mark")
    parser.add_argument("--config", default="bench.json")
    parser.add_argument("--run", dest="run_id", default="")
    parser.add_argument("--name", default="")
    try:
        ns = parser.parse_args(args)
    except ValueError as exc:
        err.write(f"{exc}\n")
        return EXIT_USAGE
    if not ns.run_id:
        err.write("--run <RUN_ID> is required\n")
        return EXIT_USAGE
    if not ns.name:
        err.write("--name <text> is required\n")
        return EXIT_USAGE
    try:
        cfg = load_config(ns.config)
    except ConfigError as exc:
        err.write(f"config error: {exc}\n")
        return EXIT_USAGE
    if stop_event is not None and stop_event.is_set():
        err.write("mark error: interrupted\n")
        return EXIT_RUNTIME
    try:
        rec = Recorder(Path(cfg.evidence_root) / ns.run_id)
        rec.mark(ns.name)
    except OSError as exc:
        err.write(f"mark error: {exc}\n")
        return EXIT_RUNTIME
    return EXIT_OK


def _run_pack(
    args: list[str],
    out: TextIO,
    err: TextIO,
    *,
    stop_event: threading.Event | None = None,
) -> int:
    parser = _ArgParser(err, "rgw-tiering-bench pack")
    parser.add_argument("--evidence", default="")
    parser.add_argument("--config", default="bench.json")
    parser.add_argument("--run", dest="run_id", default="")
    try:
        ns = parser.parse_args(args)
    except ValueError as exc:
        err.write(f"{exc}\n")
        return EXIT_USAGE

    target_dir = ns.evidence
    if not target_dir and ns.run_id:
        try:
            cfg = load_config(ns.config)
        except ConfigError as exc:
            err.write(f"config error: {exc}\n")
            return EXIT_USAGE
        target_dir = str(Path(cfg.evidence_root) / ns.run_id)
    if not target_dir:
        err.write("Either --evidence <dir> or --run <RUN_ID> is required\n")
        return EXIT_USAGE

    try:
        tar_path = pack_run(target_dir, stderr=err, stop_event=stop_event)
    except PackError as exc:
        err.write(f"pack error: {exc}\n")
        return EXIT_RUNTIME
    out.write(f"Created archive: {tar_path}\n")
    return EXIT_OK


@contextlib.contextmanager
def _stop_signal_guard() -> Iterator[threading.Event]:
    """Install one SIGINT/SIGTERM handler for the CLI invocation on the main thread."""
    stop_event = threading.Event()
    if threading.current_thread() is not threading.main_thread():
        yield stop_event
        return

    def _handle(_signum: int, _frame: Any) -> None:
        stop_event.set()

    prev_int = signal.signal(signal.SIGINT, _handle)
    prev_term = signal.signal(signal.SIGTERM, _handle)
    try:
        yield stop_event
    finally:
        signal.signal(signal.SIGINT, prev_int)
        signal.signal(signal.SIGTERM, prev_term)


def _run_export(
    args: list[str],
    _out: TextIO,
    err: TextIO,
    *,
    stop_event: threading.Event | None = None,
) -> int:
    parser = _ArgParser(err, "rgw-tiering-bench export")
    parser.add_argument("--evidence", default="")
    parser.add_argument("--out", default="")
    try:
        ns = parser.parse_args(args)
    except ValueError as exc:
        err.write(f"{exc}\n")
        return EXIT_USAGE
    if not ns.evidence:
        err.write("--evidence <dir> is required\n")
        return EXIT_USAGE
    try:
        export_run(ns.evidence, ns.out, stderr=err, stop_event=stop_event)
    except ExportError as exc:
        err.write(f"export error: {exc}\n")
        return EXIT_RUNTIME
    return EXIT_OK


def _run_compare(
    args: list[str],
    _out: TextIO,
    err: TextIO,
    *,
    stop_event: threading.Event | None = None,
) -> int:
    parser = _ArgParser(err, "rgw-tiering-bench compare")
    parser.add_argument("--evidence", action="append", default=[])
    parser.add_argument("--out", default="")
    try:
        ns = parser.parse_args(args)
    except ValueError as exc:
        err.write(f"{exc}\n")
        return EXIT_USAGE
    code, error_msg = run_compare(ns.evidence, ns.out, stderr=err, stop_event=stop_event)
    if error_msg is not None:
        err.write(f"compare error: {error_msg}\n")
    return code


def _resolve_system(cfg: Config, run_dir: Path) -> str:
    sys_name = cfg.system
    m_path = run_dir / "manifest.json"
    if m_path.is_file():
        try:
            data = json.loads(m_path.read_text(encoding="utf-8"))
            if isinstance(data, dict) and isinstance(data.get("system"), str) and data["system"]:
                sys_name = data["system"]
        except (OSError, ValueError):
            pass
    return sys_name or "agent"


def _parse_common_flags(prog: str, args: list[str], err: TextIO) -> tuple[str, str] | None:
    parser = _ArgParser(err, prog)
    parser.add_argument("--config", default="bench.json")
    parser.add_argument("--run", dest="run_id", default="")
    try:
        ns = parser.parse_args(args)
    except ValueError as exc:
        err.write(f"{exc}\n")
        return None
    if not ns.run_id:
        err.write("--run <RUN_ID> is required\n")
        return None
    return str(ns.config), str(ns.run_id)


def _run_warp_put(
    args: list[str],
    _out: TextIO,
    err: TextIO,
    *,
    stop_event: threading.Event | None = None,
) -> int:
    parsed = _parse_common_flags("rgw-tiering-bench warp put", args, err)
    if parsed is None:
        return EXIT_USAGE
    cfg_path, run_id = parsed
    try:
        creds = get_s3_credentials()
        cfg = load_config(cfg_path)
    except ConfigError as exc:
        err.write(f"{exc}\n")
        return EXIT_USAGE
    run_dir = Path(cfg.evidence_root) / run_id
    runner = Runner(run_dir)
    rec = Recorder(run_dir)
    lister = Boto3S3Lister(
        cfg.s3_endpoints[0], cfg.s3_region, creds.access_key_id, creds.secret_access_key
    )
    try:
        run_put(cfg, run_dir, runner, rec, lister, stderr=err, stop_event=stop_event)
    except ConfigError as exc:
        err.write(f"{exc}\n")
        return EXIT_USAGE
    except (WarpError, OSError) as exc:
        err.write(f"warp put error: {exc}\n")
        return EXIT_RUNTIME
    return EXIT_OK


def _run_warp_get(
    args: list[str],
    _out: TextIO,
    err: TextIO,
    *,
    stop_event: threading.Event | None = None,
) -> int:
    parsed = _parse_common_flags("rgw-tiering-bench warp get", args, err)
    if parsed is None:
        return EXIT_USAGE
    cfg_path, run_id = parsed
    try:
        get_s3_credentials()
        cfg = load_config(cfg_path)
    except ConfigError as exc:
        err.write(f"{exc}\n")
        return EXIT_USAGE
    run_dir = Path(cfg.evidence_root) / run_id
    if _resolve_system(cfg, run_dir) == "lifecycle":
        err.write("warp get is not supported for system lifecycle (settle-only)\n")
        return EXIT_USAGE
    runner = Runner(run_dir)
    rec = Recorder(run_dir)
    try:
        run_get(cfg, run_dir, runner, rec, stderr=err, stop_event=stop_event)
    except ConfigError as exc:
        err.write(f"{exc}\n")
        return EXIT_USAGE
    except (WarpError, OSError) as exc:
        err.write(f"warp get error: {exc}\n")
        return EXIT_RUNTIME
    return EXIT_OK


def _run_wait(
    args: list[str],
    _out: TextIO,
    err: TextIO,
    *,
    stop_event: threading.Event | None = None,
) -> int:
    parser = _ArgParser(err, "rgw-tiering-bench wait")
    parser.add_argument("--config", default="bench.json")
    parser.add_argument("--run", dest="run_id", default="")
    parser.add_argument("--phase", default="")
    try:
        ns = parser.parse_args(args)
    except ValueError as exc:
        err.write(f"{exc}\n")
        return EXIT_USAGE
    if not ns.run_id:
        err.write("--run is required\n")
        return EXIT_USAGE
    if ns.phase not in ("settle", "resettle"):
        err.write(f"--phase must be 'settle' or 'resettle', got {ns.phase!r}\n")
        return EXIT_USAGE
    try:
        creds = get_s3_credentials()
        cfg = load_config(ns.config)
    except ConfigError as exc:
        err.write(f"{exc}\n")
        return EXIT_USAGE
    run_dir = Path(cfg.evidence_root) / ns.run_id
    if ns.phase == "resettle" and _resolve_system(cfg, run_dir) == "lifecycle":
        err.write("wait --phase resettle is not supported for system lifecycle (settle-only)\n")
        return EXIT_USAGE
    lister = Boto3S3Lister(
        cfg.s3_endpoints[0], cfg.s3_region, creds.access_key_id, creds.secret_access_key
    )
    sampler = DefaultListingSampler(lister, cfg.bucket)
    rec = Recorder(run_dir)
    try:
        run_wait(cfg, run_dir, rec, sampler, ns.phase, stop_event=stop_event)
    except WaitConditionError as exc:
        err.write(f"wait finished: {exc}\n")
        return EXIT_CONDITION
    except (WaitRuntimeError, OSError) as exc:
        err.write(f"wait finished: {exc}\n")
        return EXIT_RUNTIME
    return EXIT_OK


def _run_preflight(
    args: list[str],
    out: TextIO,
    err: TextIO,
    *,
    stop_event: threading.Event | None = None,
) -> int:
    parser = _ArgParser(err, "rgw-tiering-bench preflight")
    parser.add_argument("--config", default="bench.json")
    try:
        ns = parser.parse_args(args)
    except ValueError as exc:
        err.write(f"{exc}\n")
        return EXIT_USAGE
    try:
        get_s3_credentials()
        cfg = load_config(ns.config)
    except ConfigError as exc:
        err.write(f"{exc}\n")
        return EXIT_USAGE
    run_id = generate_run_id()
    run_dir = Path(cfg.evidence_root) / run_id
    runner = Runner(run_dir)
    try:
        run_preflight_command_error_wrap(cfg, runner, run_id, stderr=err, stop_event=stop_event)
    except ConfigError as exc:
        err.write(f"{exc}\n")
        return EXIT_USAGE
    except (PreflightError, OSError) as exc:
        err.write(f"preflight error: {exc}\n")
        return EXIT_RUNTIME
    out.write(f"{run_id}\n")
    return EXIT_OK


def _run_collect(
    args: list[str],
    _out: TextIO,
    err: TextIO,
    *,
    stop_event: threading.Event | None = None,
) -> int:
    parsed = _parse_common_flags("rgw-tiering-bench collect", args, err)
    if parsed is None:
        return EXIT_USAGE
    cfg_path, run_id = parsed
    try:
        cfg = load_config(cfg_path)
    except ConfigError as exc:
        err.write(f"config error: {exc}\n")
        return EXIT_USAGE
    run_dir = Path(cfg.evidence_root) / run_id
    cfg.system = _resolve_system(cfg, run_dir)
    runner = Runner(run_dir)
    try:
        run_collect(cfg, run_dir, runner, stop_event=stop_event)
    except (CollectError, OSError) as exc:
        err.write(f"collect error: {exc}\n")
        return EXIT_RUNTIME
    return EXIT_OK


_HANDLERS: dict[str, Handler] = {
    "collect": _run_collect,
    "compare": _run_compare,
    "export": _run_export,
    "mark": _run_mark,
    "pack": _run_pack,
    "preflight": _run_preflight,
    "wait": _run_wait,
    "warp get": _run_warp_get,
    "warp put": _run_warp_put,
}


def register_command(name: str, handler: Handler) -> None:
    """Register a CLI subcommand handler."""
    _HANDLERS[name] = handler


def run_cli(
    args: Sequence[str],
    *,
    stdout: TextIO | None = None,
    stderr: TextIO | None = None,
) -> int:
    out = stdout if stdout is not None else sys.stdout
    err = stderr if stderr is not None else sys.stderr
    if not args:
        err.write(USAGE)
        return EXIT_USAGE

    subcmd = args[0]
    rest = list(args[1:])
    if subcmd == "warp" and rest:
        subcmd = f"warp {rest[0]}"
        rest = rest[1:]

    handler = _HANDLERS.get(subcmd)
    if handler is None:
        err.write(f"Unknown subcommand: {subcmd!r}\n")
        err.write(USAGE)
        return EXIT_USAGE
    with _stop_signal_guard() as stop_event:
        if subcmd == "pack":
            return _run_pack(rest, out, err, stop_event=stop_event)
        if subcmd == "export":
            return _run_export(rest, out, err, stop_event=stop_event)
        if subcmd == "mark":
            return _run_mark(rest, out, err, stop_event=stop_event)
        if subcmd == "collect":
            return _run_collect(rest, out, err, stop_event=stop_event)
        if subcmd == "compare":
            return _run_compare(rest, out, err, stop_event=stop_event)
        if subcmd == "export":
            return _run_export(rest, out, err, stop_event=stop_event)
        if subcmd == "pack":
            return _run_pack(rest, out, err, stop_event=stop_event)
        if subcmd == "preflight":
            return _run_preflight(rest, out, err, stop_event=stop_event)
        if subcmd == "wait":
            return _run_wait(rest, out, err, stop_event=stop_event)
        if subcmd == "warp get":
            return _run_warp_get(rest, out, err, stop_event=stop_event)
        if subcmd == "warp put":
            return _run_warp_put(rest, out, err, stop_event=stop_event)
        return handler(rest, out, err)


def main() -> None:
    try:
        code = run_cli(sys.argv[1:])
    except KeyboardInterrupt:
        sys.stderr.write("interrupted\n")
        raise SystemExit(EXIT_RUNTIME) from None
    raise SystemExit(code)
