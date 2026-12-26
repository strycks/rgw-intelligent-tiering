# SPDX-License-Identifier: LGPL-2.1-or-later
"""Evidence archive packager with secret scanning and atomic SHA256SUMS publication."""

from __future__ import annotations

import contextlib
import gzip
import hashlib
import os
import sys
import tarfile
import threading
from collections.abc import Callable
from pathlib import Path
from typing import BinaryIO, TextIO

from .secret import Scanner, format_violations

EXEMPT_PATHS: tuple[str, ...] = (
    "warp/put/warp-put.csv.zst",
    "warp/get/warp-get.csv.zst",
)


class PackError(RuntimeError):
    """Raised when secret scanning or archive packaging fails."""


class _HashingWriter:
    def __init__(self, target: BinaryIO) -> None:
        self._target = target
        self._hasher = hashlib.sha256()

    def write(self, data: bytes) -> int:
        self._hasher.update(data)
        return self._target.write(data)

    def flush(self) -> None:
        self._target.flush()

    def hexdigest(self) -> str:
        return self._hasher.hexdigest()


def _create_exclusive_binary(path: Path) -> BinaryIO:
    fd = os.open(path, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o644)
    return os.fdopen(fd, "wb")


def _safe_remove(path: Path, remove_fn: Callable[[Path], None]) -> str | None:
    try:
        remove_fn(path)
    except FileNotFoundError:
        return None
    except OSError as exc:
        return f"remove {path}: {exc}"
    return None


def _read_existing_sha_lines(sha_file: Path, run_id: str) -> list[str]:
    try:
        raw = sha_file.read_text(encoding="utf-8")
    except FileNotFoundError:
        return []
    except OSError as exc:
        raise PackError(f"failed to read SHA256SUMS: {exc}") from exc

    target_suffix = f"  {run_id}.tar.gz"
    return [
        line.rstrip("\r")
        for line in raw.splitlines()
        if line.rstrip("\r") and not line.rstrip("\r").endswith(target_suffix)
    ]


def _add_dir_walkdir_order(
    tf: tarfile.TarFile,
    cur: Path,
    run_path: Path,
    run_id: str,
    skip_paths: set[Path],
) -> None:
    """Emit tar entries in Go filepath.WalkDir lexical order (dirs before siblings after them)."""
    with os.scandir(cur) as it:
        entries = sorted(it, key=lambda entry: entry.name)
    for entry in entries:
        fpath = cur / entry.name
        if fpath.resolve() in skip_paths:
            continue
        rel = fpath.relative_to(run_path).as_posix()
        info = tf.gettarinfo(str(fpath), arcname=f"{run_id}/{rel}")
        if entry.is_dir(follow_symlinks=False):
            if not info.name.endswith("/"):
                info.name += "/"
            tf.addfile(info)
            _add_dir_walkdir_order(tf, fpath, run_path, run_id, skip_paths)
        elif info.isfile():
            with fpath.open("rb") as fh:
                tf.addfile(info, fh)
        else:
            tf.addfile(info)


def _check_stopped(stop_event: threading.Event | None) -> None:
    if stop_event is not None and stop_event.is_set():
        raise PackError("pack interrupted")


def pack_run(
    run_dir: str | Path,
    dest_dir: str | Path | None = None,
    *,
    stderr: TextIO | None = None,
    scanner: Scanner | None = None,
    rename_fn: Callable[[Path, Path], None] | None = None,
    remove_fn: Callable[[Path], None] | None = None,
    stop_event: threading.Event | None = None,
) -> Path:
    """Scan run_dir for secrets and package it into <run_id>.tar.gz with SHA256SUMS.

    stop_event is checked between steps and before the final rename swap; the CLI does
    not raise KeyboardInterrupt inside the swap itself, so direct in-process interruption
    between rename statements is outside CLI signal handling.
    """
    err_out = stderr if stderr is not None else sys.stderr
    do_rename: Callable[[Path, Path], None] = (
        rename_fn if rename_fn is not None else lambda src, dst: os.replace(src, dst)
    )
    do_remove: Callable[[Path], None] = (
        remove_fn if remove_fn is not None else lambda path: os.remove(path)
    )

    input_path = Path(run_dir)
    run_path = input_path.resolve()
    if not run_path.is_dir():
        raise PackError(f"run directory does not exist or is not a directory: {run_dir}")

    _check_stopped(stop_event)

    if dest_dir is None or str(dest_dir) == "":
        display_dest = input_path.parent
        dest_path = run_path.parent
    else:
        display_dest = Path(dest_dir)
        dest_path = display_dest
    dest_path.mkdir(parents=True, exist_ok=True)

    for rel in EXEMPT_PATHS:
        ex_path = run_path / rel
        if ex_path.is_file():
            err_out.write(f"{rel}:exempt:warp benchdata\n")

    active_scanner = scanner if scanner is not None else Scanner()
    try:
        hits, unscannables = active_scanner.scan_dir(run_path, EXEMPT_PATHS)
    except OSError as exc:
        raise PackError(f"failed to walk run directory {run_dir}: {exc}") from exc
    _check_stopped(stop_event)
    if hits or unscannables:
        for line in format_violations(hits, unscannables):
            err_out.write(line + "\n")
        raise PackError(
            f"secret scan failed with {len(hits)} hit(s) and "
            f"{len(unscannables)} unscannable file(s); aborting pack"
        )

    run_id = run_path.name
    sha_file = dest_path / "SHA256SUMS"
    existing_lines = _read_existing_sha_lines(sha_file, run_id)

    pid = os.getpid()
    tar_path = dest_path / f"{run_id}.tar.gz"
    display_tar_path = display_dest / f"{run_id}.tar.gz"
    tar_tmp = dest_path / f".{run_id}.tar.gz.tmp-{pid}"
    tar_old = dest_path / f".{run_id}.tar.gz.old-{pid}"
    sha_tmp = dest_path / f".SHA256SUMS.tmp-{pid}"
    skip_paths = {
        tar_path.resolve(),
        tar_tmp.resolve(),
        tar_old.resolve(),
        sha_tmp.resolve(),
        sha_file.resolve(),
    }

    try:
        raw_tar = _create_exclusive_binary(tar_tmp)
    except OSError as exc:
        raise PackError(f"failed to create temp tar file {tar_tmp}: {exc}") from exc

    try:
        with raw_tar:
            hashing = _HashingWriter(raw_tar)
            with (
                gzip.GzipFile(fileobj=hashing, mode="wb") as gz,
                tarfile.open(fileobj=gz, mode="w") as tf,
            ):
                _add_dir_walkdir_order(tf, run_path, run_path, run_id, skip_paths)
            sum_hex = hashing.hexdigest()
    except OSError as exc:
        rm_err = _safe_remove(tar_tmp, do_remove)
        detail = f"{exc}; {rm_err}" if rm_err else str(exc)
        raise PackError(f"failed to package archive: {detail}") from exc
    except BaseException:
        _safe_remove(tar_tmp, do_remove)
        raise

    existing_lines.append(f"{sum_hex}  {run_id}.tar.gz")
    sha_content = ("\n".join(existing_lines) + "\n").encode("utf-8")
    try:
        _check_stopped(stop_event)
        with _create_exclusive_binary(sha_tmp) as sf:
            sf.write(sha_content)
        _check_stopped(stop_event)
    except PackError:
        _safe_remove(tar_tmp, do_remove)
        _safe_remove(sha_tmp, do_remove)
        raise
    except OSError as exc:
        _safe_remove(tar_tmp, do_remove)
        _safe_remove(sha_tmp, do_remove)
        raise PackError(f"failed to write temp SHA256SUMS: {exc}") from exc
    except BaseException:
        _safe_remove(tar_tmp, do_remove)
        _safe_remove(sha_tmp, do_remove)
        raise

    has_old_tar = tar_path.exists()

    def _new_sha_on_disk() -> bool:
        try:
            return sha_file.is_file() and sha_file.read_bytes() == sha_content
        except OSError:
            return False

    def reconcile(step_err: Exception) -> PackError:
        parts = [str(step_err)]
        # Decide recovery strictly by what is on disk so interruptions after a
        # rename never pair the old archive with the new checksum (or vice versa).
        if _new_sha_on_disk():
            if tar_tmp.exists():
                try:
                    do_rename(tar_tmp, tar_path)
                except OSError as exc:
                    parts.append(f"finish publishing {tar_path}: {exc}")
            for leftover in (tar_old, sha_tmp):
                err = _safe_remove(leftover, do_remove)
                if err:
                    parts.append(err)
            return PackError("; ".join(parts))

        if has_old_tar:
            if tar_old.exists():
                try:
                    do_rename(tar_old, tar_path)
                except FileNotFoundError:
                    pass
                except OSError as exc:
                    parts.append(f"restore backup {tar_old} to {tar_path}: {exc}")
        else:
            err = _safe_remove(tar_path, do_remove)
            if err:
                parts.append(err)
        for tmp in (tar_tmp, sha_tmp):
            err = _safe_remove(tmp, do_remove)
            if err:
                parts.append(err)
        return PackError("; ".join(parts))

    if has_old_tar:
        try:
            do_rename(tar_path, tar_old)
        except OSError as exc:
            raise reconcile(PackError(f"backup existing tar {tar_path}: {exc}")) from exc
        except BaseException:
            reconcile(PackError(f"backup existing tar {tar_path} interrupted"))
            raise

    try:
        do_rename(tar_tmp, tar_path)
    except OSError as exc:
        raise reconcile(PackError(f"publish tar {tar_path}: {exc}")) from exc
    except BaseException:
        reconcile(PackError(f"publish tar {tar_path} interrupted"))
        raise

    try:
        do_rename(sha_tmp, sha_file)
    except OSError as exc:
        raise reconcile(PackError(f"publish SHA256SUMS {sha_file}: {exc}")) from exc
    except BaseException:
        reconcile(PackError(f"publish SHA256SUMS {sha_file} interrupted"))
        raise

    if has_old_tar:
        with contextlib.suppress(FileNotFoundError):
            try:
                do_remove(tar_old)
            except OSError as exc:
                err_out.write(f"warning: failed to remove {tar_old}: {exc}\n")

    return display_tar_path
