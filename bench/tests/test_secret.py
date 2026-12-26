# SPDX-License-Identifier: LGPL-2.1-or-later
"""Tests for credential secret scanning including zstd streams and split read blocks."""

from __future__ import annotations

from pathlib import Path

import pytest
import zstandard

from rgw_tiering_bench.secret import Scanner, format_violations


def _write_zstd(path: Path, data: bytes) -> bytes:
    cctx = zstandard.ZstdCompressor(level=1)
    compressed: bytes = cctx.compress(data)
    path.write_bytes(compressed)
    return compressed


def test_secret_scanner_patterns_zstd_and_exemptions(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    env_secret = "8chars!!"
    monkeypatch.setenv("AWS_SECRET_ACCESS_KEY", env_secret)
    scanner = Scanner()

    # 1. Clean file.
    clean = tmp_path / "clean.txt"
    clean.write_text("benign content\nclean line\n", encoding="utf-8")
    hits, unsc = scanner.scan_file(clean)
    assert hits == [] and unsc == []

    # 2. All patterns plus 8-char env secret.
    dirty = tmp_path / "dirty.txt"
    fake_cephx = "key = " + "AQB/9xVlm" + "abcdef1234567890" + "abcdef12345678=="
    fake_ak = "AKIA" + "IOSFODNN7EXAMPLE"
    dirty_lines = [
        f"line 1: {fake_ak}",
        "line 2: aws_secret_access_key = my_key",
        "line 3: AWS_SECRET_ACCESS_KEY=my_key",
        f"line 4: {fake_cephx}",
        "line 5: [client.rgw-tiering-agent]",
        "line 6: -----BEGIN RSA PRIVATE KEY-----",
        f"line 7: exact match: {env_secret}",
    ]
    dirty.write_text("\n".join(dirty_lines), encoding="utf-8")
    hits_dirty, unsc_dirty = scanner.scan_file(dirty)
    assert unsc_dirty == []
    assert {h.pattern_id for h in hits_dirty} == {
        "AWS_ACCESS_KEY_ID",
        "AWS_SECRET_ACCESS_KEY_WORD",
        "AWS_SECRET_ACCESS_KEY_ENV",
        "CEPHX_KEY",
        "CLIENT_KEYRING_HEADER",
        "PRIVATE_KEY",
        "ENV_SECRET_EXACT_MATCH",
    }

    # Ceph log exempts [client.*] header only.
    ceph_log = tmp_path / "ceph-rgw.log"
    ceph_log.write_text("[client.rgw.1] startup\n", encoding="utf-8")
    hits_ceph, unsc_ceph = scanner.scan_file(ceph_log)
    assert hits_ceph == [] and unsc_ceph == []

    # 3. Valid zstd file with secret after the 64 MiB mark.
    zstd_large = tmp_path / "large_secret.zst"
    cctx = zstandard.ZstdCompressor(level=1)
    one_mib_line = (b"a" * (1024 * 1024 - 1)) + b"\n"
    with zstd_large.open("wb") as fh, cctx.stream_writer(fh) as writer:
        for _ in range(65):
            writer.write(one_mib_line)
        writer.write((fake_cephx + "\n").encode("utf-8"))
    full_zstd = zstd_large.read_bytes()
    hits_zstd, unsc_zstd = scanner.scan_file(zstd_large)
    assert unsc_zstd == []
    assert any(h.pattern_id == "CEPHX_KEY" for h in hits_zstd)

    # 4. Truncated zstd after the 64 MiB mark -> unscannable.
    trunc_zstd = tmp_path / "truncated.zst"
    trunc_zstd.write_bytes(full_zstd[:-50])
    hits_t, unsc_t = scanner.scan_file(trunc_zstd)
    assert hits_t == []
    assert len(unsc_t) == 1 and unsc_t[0].reason == "zstd decompression failed"

    # 5. 0-byte zst -> bad zstd magic.
    empty_zst = tmp_path / "empty.zst"
    empty_zst.write_bytes(b"")
    hits_e, unsc_e = scanner.scan_file(empty_zst)
    assert hits_e == [] and len(unsc_e) == 1 and unsc_e[0].reason == "bad zstd magic"

    # 6. Plain text named .zst -> bad zstd magic.
    corrupt_zst = tmp_path / "corrupt.zst"
    corrupt_zst.write_bytes(b"this is plain text not zstd")
    hits_c, unsc_c = scanner.scan_file(corrupt_zst)
    assert hits_c == [] and len(unsc_c) == 1 and unsc_c[0].reason == "bad zstd magic"

    # 7. Unsupported archive extensions -> unscannable.
    for ext in (
        "test.tgz",
        "test.tar",
        "test.xz",
        "test.GZ",
        "test.tar.gz",
        "test.zip",
        "test.bz2",
    ):
        arch = tmp_path / ext
        arch.write_bytes(b"dummy archive")
        h_arch, u_arch = scanner.scan_file(arch)
        assert h_arch == []
        assert len(u_arch) == 1 and u_arch[0].reason == "unsupported archive format"

    # 8. ScanDir exempt matches exact relative path only.
    scan_root = tmp_path / "exempt_root"
    ex_file = scan_root / "warp" / "put" / "warp-put.csv.zst"
    other_file = scan_root / "other" / "warp-put.csv.zst"
    ex_file.parent.mkdir(parents=True)
    other_file.parent.mkdir(parents=True)
    _write_zstd(ex_file, (fake_cephx + "\n").encode("utf-8"))
    _write_zstd(other_file, (fake_cephx + "\n").encode("utf-8"))
    ex_hits, ex_unsc = scanner.scan_dir(scan_root, ["warp/put/warp-put.csv.zst"])
    assert ex_unsc == []
    assert len(ex_hits) == 1
    assert "other/warp-put.csv.zst" in ex_hits[0].file_path

    # 9. Formatted violations never leak secret text.
    violations = format_violations(hits_dirty + hits_zstd, unsc_c + unsc_e)
    for line in violations:
        assert env_secret not in line
        assert fake_ak not in line
        assert "AQB/9xVlm" not in line

    # 10. Files under .git are scanned too.
    git_root = tmp_path / "git_scan"
    (git_root / ".git").mkdir(parents=True)
    (git_root / "x" / ".git" / "objects").mkdir(parents=True)
    (git_root / ".git" / "config").write_text(fake_cephx + "\n", encoding="utf-8")
    (git_root / "x" / ".git" / "objects" / "y").write_text(fake_cephx + "\n", encoding="utf-8")
    git_hits, git_unsc = scanner.scan_dir(git_root)
    assert git_unsc == []
    assert len(git_hits) == 2


def test_secret_split_across_read_blocks(tmp_path: Path) -> None:
    # Force a tiny read block so the secret spans multiple chunks.
    scanner = Scanner(env_secrets=[], chunk_bytes=8)
    target = tmp_path / "split.txt"
    payload = "0123456" + "AKIA" + "IOSFODNN7EXAMPLE\n"
    target.write_text(payload, encoding="utf-8")
    hits, unsc = scanner.scan_file(target)
    assert unsc == []
    assert len(hits) == 1
    assert hits[0].pattern_id == "AWS_ACCESS_KEY_ID"
    assert hits[0].line_num == 1


def test_secret_scanner_json_keys_escaped_env_and_dir_symlink(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    env_secret = "part1/part2/secret"
    escaped_env = env_secret.replace("/", r"\/")
    monkeypatch.setenv("AWS_SECRET_ACCESS_KEY", env_secret)
    scanner = Scanner()

    # JSON secret_key and access_key with whitespace and \/ escaping, plus escaped env secret.
    json_file = tmp_path / "rgw.json"
    json_file.write_text(
        "{\n"
        '  "access_key" : "FAKEAK123456",\n'
        '  "secret_key": "fake\\/sec\\/value",\n'
        f'  "raw_escaped": "{escaped_env}"\n'
        "}\n",
        encoding="utf-8",
    )
    hits, unsc = scanner.scan_file(json_file)
    assert unsc == []
    pattern_ids = {h.pattern_id for h in hits}
    assert "JSON_ACCESS_KEY" in pattern_ids
    assert "JSON_SECRET_KEY" in pattern_ids
    assert "ENV_SECRET_EXACT_MATCH" in pattern_ids

    # Symlink to a directory must be reported as unscannable (not silently skipped).
    scan_root = tmp_path / "sym_root"
    scan_root.mkdir()
    outside = tmp_path / "outside_dir"
    outside.mkdir()
    (outside / "note.txt").write_text("hello\n", encoding="utf-8")
    (scan_root / "linkdir").symlink_to(outside)
    sym_hits, sym_unsc = scanner.scan_dir(scan_root)
    assert sym_hits == []
    assert any("linkdir" in u.file_path for u in sym_unsc)


def test_secret_scanner_missing_dir_and_walk_error(tmp_path: Path) -> None:
    scanner = Scanner(env_secrets=[])
    with pytest.raises(OSError):
        scanner.scan_dir(tmp_path / "does-not-exist")

    import os

    if os.geteuid() != 0:
        unreadable = tmp_path / "unreadable_root"
        sub = unreadable / "sub"
        sub.mkdir(parents=True)
        (sub / "a.txt").write_text("clean\n", encoding="utf-8")
        sub.chmod(0o000)
        try:
            with pytest.raises(OSError):
                scanner.scan_dir(unreadable)
        finally:
            sub.chmod(0o755)


def test_secret_scanner_escaped_json_and_redacted_values(tmp_path: Path) -> None:
    scanner = Scanner(env_secrets=[])

    # Escaped JSON (JSON inside a JSON string) must be caught.
    esc_file = tmp_path / "escaped.json"
    esc_file.write_text(
        r'{"stdout":"{\"secret_key\":\"fake\/sec\/1\",\"access_key\":\"FAKE_AK_1\"}"}' + "\n",
        encoding="utf-8",
    )
    hits, unsc = scanner.scan_file(esc_file)
    assert unsc == []
    pids = {h.pattern_id for h in hits}
    assert "JSON_ESCAPED_SECRET_KEY" in pids
    assert "JSON_ESCAPED_ACCESS_KEY" in pids

    # Values that are exactly [REDACTED] in any form must NOT trigger a hit.
    clean_file = tmp_path / "redacted.txt"
    clean_file.write_text(
        '"secret_key": "[REDACTED]"\n'
        '"access_key": "[REDACTED]"\n'
        r"{\"secret_key\":\"[REDACTED]\",\"access_key\":\"[REDACTED]\"}" + "\n"
        "AWS_SECRET_ACCESS_KEY=[REDACTED]\n"
        "aws_secret_access_key=[REDACTED]\n",
        encoding="utf-8",
    )
    clean_hits, clean_unsc = scanner.scan_file(clean_file)
    assert clean_unsc == []
    assert clean_hits == [], f"unexpected false positives: {clean_hits}"

    # A real secret on the SAME line as [REDACTED] must still trigger a hit.
    mixed_file = tmp_path / "mixed.txt"
    mixed_file.write_text(
        '"secret_key": "[REDACTED]", "secret_key": "REAL_VAL_123"\n'
        r"{\"access_key\":\"[REDACTED]\",\"access_key\":\"REAL_AK_456\"}" + "\n"
        "AWS_SECRET_ACCESS_KEY=[REDACTED] AWS_SECRET_ACCESS_KEY=real_env_val\n",
        encoding="utf-8",
    )
    mixed_hits, mixed_unsc = scanner.scan_file(mixed_file)
    assert mixed_unsc == []
    assert {h.line_num for h in mixed_hits} == {1, 2, 3}
