# SPDX-License-Identifier: LGPL-2.1-or-later
"""Command-line interface for rgw-tiering-bench."""

from __future__ import annotations

import argparse
import contextlib
import signal
import sys
import threading
from collections.abc import Callable, Iterator, Sequence
from pathlib import Path
from typing import Any, TextIO

from .compare import run_compare
from .config import EXIT_OK, EXIT_RUNTIME, EXIT_USAGE, ConfigError, load_config
from .export import ExportError, export_run
from .pack import PackError, pack_run
from .phases import Recorder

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


_HANDLERS: dict[str, Handler] = {
    "compare": _run_compare,
    "export": _run_export,
    "mark": _run_mark,
    "pack": _run_pack,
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
        if subcmd == "compare":
            return _run_compare(rest, out, err, stop_event=stop_event)
        return handler(rest, out, err)


def main() -> None:
    try:
        code = run_cli(sys.argv[1:])
    except KeyboardInterrupt:
        sys.stderr.write("interrupted\n")
        raise SystemExit(EXIT_RUNTIME) from None
    raise SystemExit(code)
