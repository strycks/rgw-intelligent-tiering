# SPDX-License-Identifier: LGPL-2.1-or-later
"""Command-line interface for rgw-tiering-bench."""

from __future__ import annotations

import argparse
import sys
from collections.abc import Callable, Sequence
from pathlib import Path
from typing import TextIO

from .config import EXIT_OK, EXIT_RUNTIME, EXIT_USAGE, ConfigError, load_config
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
        super().__init__(prog=prog, add_help=False)
        self._err = err

    def error(self, message: str) -> None:  # type: ignore[override]
        raise ValueError(message)


def _run_mark(args: list[str], _out: TextIO, err: TextIO) -> int:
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
    try:
        rec = Recorder(Path(cfg.evidence_root) / ns.run_id)
        rec.mark(ns.name)
    except OSError as exc:
        err.write(f"mark error: {exc}\n")
        return EXIT_RUNTIME
    return EXIT_OK


_HANDLERS: dict[str, Handler] = {
    "mark": _run_mark,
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
    return handler(rest, out, err)


def main() -> None:
    raise SystemExit(run_cli(sys.argv[1:]))
