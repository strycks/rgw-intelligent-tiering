# SPDX-License-Identifier: LGPL-2.1-or-later
"""Secret scanner for benchmark evidence directories and zstd-compressed logs."""

from __future__ import annotations

import os
import posixpath
import re
from collections.abc import Sequence
from dataclasses import dataclass
from pathlib import Path
from typing import BinaryIO

import zstandard

MAX_LINE_BYTES = 16 * 1024 * 1024  # 16 MiB
DEFAULT_CHUNK_BYTES = 64 * 1024  # 64 KiB
_ZSTD_MAGIC = b"\x28\xb5\x2f\xfd"
_UNSUPPORTED_EXTS = (".gz", ".tgz", ".tar", ".zip", ".xz", ".bz2")


@dataclass(slots=True)
class SecretHit:
    file_path: str
    line_num: int
    pattern_id: str


@dataclass(slots=True)
class UnscannableFile:
    file_path: str
    reason: str


@dataclass(frozen=True, slots=True)
class PatternDef:
    pattern_id: str
    regex: re.Pattern[bytes]
    value_group: int | None = None


_REDACTED_BYTES = b"[REDACTED]"

DEFAULT_PATTERNS: tuple[PatternDef, ...] = (
    PatternDef("AWS_ACCESS_KEY_ID", re.compile(rb"AKIA[0-9A-Z]{16}")),
    PatternDef(
        "AWS_SECRET_ACCESS_KEY_WORD",
        re.compile(
            rb"(?i)aws_secret_access_key"
            rb'(?!\s*=\s*\[REDACTED\](?![^\s"\',;}])'
            rb'|\s*:\s*"\[REDACTED\]"'
            rb'|\s*:\s*\\"\[REDACTED\]\\")'
        ),
    ),
    PatternDef(
        "AWS_SECRET_ACCESS_KEY_ENV",
        re.compile(rb"""AWS_SECRET_ACCESS_KEY=([^\s"',;}]*)"""),
        value_group=1,
    ),
    PatternDef("CEPHX_KEY", re.compile(rb"key\s*=\s*[A-Za-z0-9+/]{38,}==")),
    PatternDef("CLIENT_KEYRING_HEADER", re.compile(rb"\[client\.[^\]]+\]")),
    PatternDef("PRIVATE_KEY", re.compile(rb"BEGIN [A-Z0-9_\- ]*PRIVATE KEY")),
    PatternDef(
        "JSON_SECRET_KEY",
        re.compile(rb'(?i)"secret_key"\s*:\s*"((?:\\.|[^"\\])+)"'),
        value_group=1,
    ),
    PatternDef(
        "JSON_ACCESS_KEY",
        re.compile(rb'(?i)"access_key"\s*:\s*"((?:\\.|[^"\\])+)"'),
        value_group=1,
    ),
    PatternDef(
        "JSON_ESCAPED_SECRET_KEY",
        re.compile(rb'(?i)\\"secret_key\\"\s*:\s*\\"((?:\\\\.|\\(?!")|[^"\\])+)\\"'),
        value_group=1,
    ),
    PatternDef(
        "JSON_ESCAPED_ACCESS_KEY",
        re.compile(rb'(?i)\\"access_key\\"\s*:\s*\\"((?:\\\\.|\\(?!")|[^"\\])+)\\"'),
        value_group=1,
    ),
)


class _LineTooLongError(Exception):
    pass


def _collect_env_secrets() -> list[bytes]:
    secrets: list[bytes] = []
    aws_secret = os.environ.get("AWS_SECRET_ACCESS_KEY", "")
    if aws_secret:
        secrets.append(aws_secret.encode("utf-8"))
    for key, val in os.environ.items():
        if not val:
            continue
        upper = key.upper()
        if upper == "AWS_SECRET_ACCESS_KEY":
            continue
        if "SECRET" in upper or "PASSWORD" in upper or "KEYRING" in upper:
            secrets.append(val.encode("utf-8"))
    return secrets


class _ZstdStreamReader:
    """Decompresses one or more zstd frames and raises ZstdError on truncation."""

    def __init__(self, fh: BinaryIO, read_size: int = DEFAULT_CHUNK_BYTES) -> None:
        self._fh = fh
        self._read_size = read_size
        self._dctx = zstandard.ZstdDecompressor()
        self._dobj = self._dctx.decompressobj()
        self._pending = b""
        self._in_frame = False
        self._eof = False

    def read(self, size: int = -1) -> bytes:
        want = self._read_size if size < 0 else size
        if self._eof:
            return b""
        out = bytearray()
        while len(out) < want:
            if not self._pending:
                self._pending = self._fh.read(self._read_size)
                if not self._pending:
                    # Reaching EOF before finishing an active frame means truncation.
                    if self._in_frame and not self._dobj.eof:
                        raise zstandard.ZstdError("truncated zstd frame")
                    self._eof = True
                    break
            self._in_frame = True
            data = self._dobj.decompress(self._pending)
            if data:
                out.extend(data)
            if self._dobj.eof:
                unused = self._dobj.unused_data
                self._dobj = self._dctx.decompressobj()
                self._in_frame = False
                self._pending = unused
            else:
                self._pending = b""
        return bytes(out)


def _expand_env_secret_variants(values: Sequence[bytes]) -> list[bytes]:
    out: list[bytes] = []
    seen: set[bytes] = set()
    for val in values:
        if not val:
            continue
        for variant in (val, val.replace(b"/", rb"\/"), val.replace(b"/", rb"\\/")):
            if variant not in seen:
                out.append(variant)
                seen.add(variant)
    return out


def _raise_walk_error(exc: OSError) -> None:
    raise exc


class Scanner:
    """Scans files and directories for credentials without ever emitting matched content."""

    def __init__(
        self,
        *,
        patterns: Sequence[PatternDef] = DEFAULT_PATTERNS,
        env_secrets: Sequence[str] | None = None,
        chunk_bytes: int = DEFAULT_CHUNK_BYTES,
    ) -> None:
        self._patterns = list(patterns)
        raw_secrets = (
            _collect_env_secrets()
            if env_secrets is None
            else [s.encode("utf-8") for s in env_secrets if s]
        )
        self._env_secrets = _expand_env_secret_variants(raw_secrets)
        self._chunk_bytes = chunk_bytes

    def add_env_secret(self, value: str) -> None:
        if value:
            self._env_secrets = _expand_env_secret_variants(
                [*self._env_secrets, value.encode("utf-8")]
            )

    def scan_file(self, file_path: str | Path) -> tuple[list[SecretHit], list[UnscannableFile]]:
        path_str = str(file_path)
        lower = Path(path_str).name.lower()
        if lower.endswith(_UNSUPPORTED_EXTS):
            return [], [UnscannableFile(path_str, "unsupported archive format")]

        if lower.endswith(".zst"):
            return self._scan_zstd(Path(path_str), path_str)

        try:
            with Path(path_str).open("rb") as fh:
                return self._scan_stream(fh, path_str, is_zstd=False)
        except OSError as exc:
            return [], [UnscannableFile(path_str, str(exc))]

    def _scan_zstd(
        self, path: Path, path_str: str
    ) -> tuple[list[SecretHit], list[UnscannableFile]]:
        try:
            fh = path.open("rb")
        except OSError as exc:
            return [], [UnscannableFile(path_str, str(exc))]

        with fh:
            magic = fh.read(4)
            if len(magic) < 4 or magic != _ZSTD_MAGIC:
                return [], [UnscannableFile(path_str, "bad zstd magic")]
            try:
                fh.seek(0)
            except OSError as exc:
                return [], [UnscannableFile(path_str, str(exc))]
            try:
                reader = _ZstdStreamReader(fh, read_size=self._chunk_bytes)
                return self._scan_stream(reader, path_str, is_zstd=True)
            except (zstandard.ZstdError, OSError):
                return [], [UnscannableFile(path_str, "zstd decompression failed")]

    def _scan_stream(
        self, reader: BinaryIO | _ZstdStreamReader, file_path: str, *, is_zstd: bool
    ) -> tuple[list[SecretHit], list[UnscannableFile]]:
        hits: list[SecretHit] = []
        is_ceph_log = "ceph" in file_path and (file_path.endswith(".log") or "ceph-" in file_path)
        pending = bytearray()
        line_num = 0

        try:
            while True:
                chunk = reader.read(self._chunk_bytes)
                if not chunk:
                    if pending:
                        line_num += 1
                        self._check_line(bytes(pending), file_path, line_num, is_ceph_log, hits)
                    break
                start = 0
                while True:
                    nl = chunk.find(b"\n", start)
                    if nl == -1:
                        pending.extend(chunk[start:])
                        if len(pending) > MAX_LINE_BYTES:
                            raise _LineTooLongError
                        break
                    pending.extend(chunk[start:nl])
                    if len(pending) > MAX_LINE_BYTES:
                        raise _LineTooLongError
                    line_num += 1
                    line = bytes(pending).rstrip(b"\r")
                    pending.clear()
                    self._check_line(line, file_path, line_num, is_ceph_log, hits)
                    start = nl + 1
        except _LineTooLongError:
            return [], [UnscannableFile(file_path, "line exceeds 16 MiB")]
        except zstandard.ZstdError:
            return [], [UnscannableFile(file_path, "zstd decompression failed")]
        except OSError as exc:
            if is_zstd:
                return [], [UnscannableFile(file_path, "zstd decompression failed")]
            return [], [UnscannableFile(file_path, f"read error: {exc}")]

        return hits, []

    def _check_line(
        self,
        line: bytes,
        file_path: str,
        line_num: int,
        is_ceph_log: bool,
        hits: list[SecretHit],
    ) -> None:
        for secret in self._env_secrets:
            if secret and secret in line:
                hits.append(SecretHit(file_path, line_num, "ENV_SECRET_EXACT_MATCH"))
        for pat in self._patterns:
            if pat.pattern_id == "CLIENT_KEYRING_HEADER" and is_ceph_log:
                continue
            for match in pat.regex.finditer(line):
                if pat.value_group is not None and match.group(pat.value_group) == _REDACTED_BYTES:
                    continue
                hits.append(SecretHit(file_path, line_num, pat.pattern_id))
                break

    def scan_dir(
        self, dir_path: str | Path, exempt_paths: Sequence[str] = ()
    ) -> tuple[list[SecretHit], list[UnscannableFile]]:
        """Walk dir_path (including hidden directories) and scan every file except exempt_paths."""
        root = Path(dir_path)
        if not root.exists():
            raise FileNotFoundError(f"scan directory does not exist: {root}")
        if not root.is_dir():
            raise NotADirectoryError(f"scan path is not a directory: {root}")
        exempt_set = {posixpath.normpath(p.replace("\\", "/")) for p in exempt_paths}
        all_hits: list[SecretHit] = []
        all_unscannable: list[UnscannableFile] = []

        for current_root, dirs, files in os.walk(root, onerror=_raise_walk_error):
            dirs.sort()
            files.sort()
            cur_path = Path(current_root)
            for dname in list(dirs):
                dpath = cur_path / dname
                if os.path.islink(dpath):
                    rel = dpath.relative_to(root).as_posix()
                    dirs.remove(dname)
                    if posixpath.normpath(rel) in exempt_set:
                        continue
                    all_unscannable.append(UnscannableFile(str(dpath), "symlink not scanned"))
            for fname in files:
                fpath = cur_path / fname
                rel = fpath.relative_to(root).as_posix()
                if posixpath.normpath(rel) in exempt_set:
                    continue
                if os.path.islink(fpath):
                    all_unscannable.append(UnscannableFile(str(fpath), "symlink not scanned"))
                    continue
                hits, unscannable = self.scan_file(fpath)
                all_hits.extend(hits)
                all_unscannable.extend(unscannable)
        return all_hits, all_unscannable


def format_hits(hits: Sequence[SecretHit]) -> list[str]:
    return [f"{h.file_path}:{h.line_num}:{h.pattern_id}" for h in hits]


def format_violations(
    hits: Sequence[SecretHit], unscannables: Sequence[UnscannableFile]
) -> list[str]:
    lines = format_hits(hits)
    lines.extend(f"{u.file_path}:unscannable:{u.reason}" for u in unscannables)
    return lines
