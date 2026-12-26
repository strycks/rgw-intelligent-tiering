# SPDX-License-Identifier: LGPL-2.1-or-later
"""Locate test programs and the Lua module using the same build search order."""

import os
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def binary(variable, component, name):
    override = os.getenv(variable)
    candidates = (
        [Path(override)]
        if override
        else [
            ROOT / "build-debug" / component / name,
            ROOT / "build-release" / component / name,
            Path(os.getenv("CEPH_BUILD", "/ceph/build")) / "bin" / name,
        ]
    )
    for path in candidates:
        if path.is_file() and os.access(path, os.R_OK if name.endswith(".so") else os.X_OK):
            return path.resolve()
    raise RuntimeError(f"Cannot use {name} at {candidates}. Build it or set {variable}")
