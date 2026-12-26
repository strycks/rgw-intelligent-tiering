# SPDX-License-Identifier: LGPL-2.1-or-later
"""Command-line interface for rgw-tiering-bench."""

from __future__ import annotations

import sys
from collections.abc import Callable, Sequence
from typing import TextIO

from .config import EXIT_USAGE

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

_HANDLERS: dict[str, Handler] = {}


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
