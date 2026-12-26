# SPDX-License-Identifier: LGPL-2.1-or-later
"""Tests for evidence packing, secret scan enforcement, exemptions, and SHA256SUMS rollback."""

from __future__ import annotations

import hashlib
import io
import json
import os
import tarfile
from pathlib import Path

import pytest
import zstandard

from rgw_tiering_bench.cli import run_cli
from rgw_tiering_bench.config import EXIT_OK, EXIT_RUNTIME
from rgw_tiering_bench.pack import PackError, pack_run

FIXTURES_DIR = Path(__file__).parent / "fixtures"
FAKE_CEPHX = "key = " + "AQB/9xVlm" + "abcdef1234567890" + "abcdef12345678==\n"


def _write_zstd_secret(path: Path) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    header = (
        "idx thread op client_id n_objects bytes endpoint file error "
        "start first_byte last_byte end duration_ns cat\n"
    )
    cctx = zstandard.ZstdCompressor()
    path.write_bytes(cctx.compress((header + FAKE_CEPHX).encode("utf-8")))


def _sha256_hex(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def _tar_names(tar_path: Path) -> list[str]:
    with tarfile.open(tar_path, "r:gz") as tf:
        return sorted(
            f"{m.name}/" if m.isdir() and not m.name.endswith("/") else m.name
            for m in tf.getmembers()
        )


def test_clean_pack_and_go_golden_result(tmp_path: Path) -> None:
    run_dir = tmp_path / "RUN_CLEAN"
    run_dir.mkdir()
    (run_dir / "manifest.json").write_text('{"run_id":"RUN_CLEAN"}', encoding="utf-8")
    (run_dir / "data.txt").write_text("benign data line\n", encoding="utf-8")

    tar_path = pack_run(run_dir, tmp_path, stderr=io.StringIO())
    assert tar_path.is_file()
    sha_text = (tmp_path / "SHA256SUMS").read_text(encoding="utf-8")
    assert "RUN_CLEAN.tar.gz" in sha_text
    assert _sha256_hex(tar_path) in sha_text

    # Compare archive members and exempt stderr line with Go golden output.
    golden = json.loads((FIXTURES_DIR / "go_pack_result.json").read_text(encoding="utf-8"))
    g_run = tmp_path / "RUN_GOLDEN"
    (g_run / "warp" / "put").mkdir(parents=True)
    (g_run / "manifest.json").write_text('{"run_id":"RUN_GOLDEN"}\n', encoding="utf-8")
    _write_zstd_secret(g_run / "warp" / "put" / "warp-put.csv.zst")
    err = io.StringIO()
    g_tar = pack_run(g_run, tmp_path, stderr=err)
    assert g_tar.name == golden["archive_name"]
    assert _tar_names(g_tar) == golden["members"]
    assert err.getvalue().strip() == golden["stderr"]


def test_warp_benchdata_exempt(tmp_path: Path) -> None:
    run_dir = tmp_path / "RUN_EXEMPT"
    run_dir.mkdir()
    (run_dir / "manifest.json").write_text('{"run_id":"RUN_EXEMPT"}', encoding="utf-8")
    _write_zstd_secret(run_dir / "warp" / "put" / "warp-put.csv.zst")
    _write_zstd_secret(run_dir / "warp" / "get" / "warp-get.csv.zst")

    err = io.StringIO()
    tar_path = pack_run(run_dir, tmp_path, stderr=err)
    assert tar_path.is_file()
    exempt_lines = [
        line for line in err.getvalue().splitlines() if line.endswith(":exempt:warp benchdata")
    ]
    assert exempt_lines == [
        "warp/put/warp-put.csv.zst:exempt:warp benchdata",
        "warp/get/warp-get.csv.zst:exempt:warp benchdata",
    ]
    names = _tar_names(tar_path)
    assert "RUN_EXEMPT/warp/put/warp-put.csv.zst" in names
    assert "RUN_EXEMPT/warp/get/warp-get.csv.zst" in names


@pytest.mark.parametrize("bad_path", ["warp/put/other.csv.zst", "x/warp-put.csv.zst"])
def test_non_exempt_warp_paths_abort(tmp_path: Path, bad_path: str) -> None:
    run_dir = tmp_path / "RUN_BAD"
    run_dir.mkdir()
    (run_dir / "manifest.json").write_text('{"run_id":"RUN_BAD"}', encoding="utf-8")
    _write_zstd_secret(run_dir / bad_path)

    with pytest.raises(PackError):
        pack_run(run_dir, tmp_path, stderr=io.StringIO())
    assert not (tmp_path / "RUN_BAD.tar.gz").exists()


def test_secret_hit_and_unscannable_abort_pack(tmp_path: Path) -> None:
    run_secret = tmp_path / "RUN_SECRET"
    run_secret.mkdir()
    (run_secret / "ceph.keyring").write_text(
        "[client.admin]\nkey = AQAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA==\n",
        encoding="utf-8",
    )
    err = io.StringIO()
    with pytest.raises(PackError):
        pack_run(run_secret, tmp_path, stderr=err)
    assert not (tmp_path / "RUN_SECRET.tar.gz").exists()
    assert "AQAAAA" not in err.getvalue()

    run_unsc = tmp_path / "RUN_UNSCANNABLE"
    run_unsc.mkdir()
    (run_unsc / "nested.tar.gz").write_bytes(b"some tar.gz data")
    with pytest.raises(PackError):
        pack_run(run_unsc, tmp_path, stderr=io.StringIO())
    assert not (tmp_path / "RUN_UNSCANNABLE.tar.gz").exists()


def test_git_paths_secrets_and_clean(tmp_path: Path) -> None:
    run_dir = tmp_path / "RUN_GIT"
    f1 = run_dir / ".git" / "config"
    f2 = run_dir / "x" / ".git" / "objects" / "y"
    f1.parent.mkdir(parents=True)
    f2.parent.mkdir(parents=True)
    f1.write_text(FAKE_CEPHX, encoding="utf-8")
    f2.write_text(FAKE_CEPHX, encoding="utf-8")

    err = io.StringIO()
    with pytest.raises(PackError):
        pack_run(run_dir, tmp_path, stderr=err)
    assert not (tmp_path / "RUN_GIT.tar.gz").exists()
    assert "AQB/9xVlm" not in err.getvalue()

    f1.write_text("clean config\n", encoding="utf-8")
    f2.write_text("clean object\n", encoding="utf-8")
    tar_path = pack_run(run_dir, tmp_path, stderr=io.StringIO())
    names = _tar_names(tar_path)
    assert "RUN_GIT/.git/config" in names
    assert "RUN_GIT/x/.git/objects/y" in names


def test_repack_success_preserves_other_entries(tmp_path: Path) -> None:
    run_dir = tmp_path / "RUN_REPACK"
    run_dir.mkdir()
    data = run_dir / "data.txt"
    data.write_text("version 1\n", encoding="utf-8")
    tar1 = pack_run(run_dir, tmp_path, stderr=io.StringIO())
    hash1 = _sha256_hex(tar1)

    sha_file = tmp_path / "SHA256SUMS"
    other = "1111222233334444555566667777888899990000aaaaabbbbbcccccdddddeeeee  OTHER_RUN.tar.gz"
    sha_file.write_text(other + "\n" + sha_file.read_text(encoding="utf-8"), encoding="utf-8")

    data.write_text("version 2 modified\n", encoding="utf-8")
    tar2 = pack_run(run_dir, tmp_path, stderr=io.StringIO())
    hash2 = _sha256_hex(tar2)
    assert hash1 != hash2

    lines = sha_file.read_text(encoding="utf-8").splitlines()
    assert other in lines
    repack_lines = [line for line in lines if line.endswith("RUN_REPACK.tar.gz")]
    assert len(repack_lines) == 1
    assert repack_lines[0].startswith(hash2)


def test_repack_failures_preserve_old_state_and_rollback(tmp_path: Path) -> None:
    def setup_pack(sub: str) -> tuple[Path, Path, str, str]:
        dest = tmp_path / sub
        run_dir = dest / "RUN_PRESERVE"
        run_dir.mkdir(parents=True)
        (run_dir / "data.txt").write_text("initial\n", encoding="utf-8")
        tar_path = pack_run(run_dir, dest, stderr=io.StringIO())
        return dest, run_dir, _sha256_hex(tar_path), (dest / "SHA256SUMS").read_text()

    def assert_no_tmp(dest: Path) -> None:
        assert not [p for p in dest.iterdir() if ".tmp-" in p.name]

    # Scan failure
    dest, run_dir, orig_hash, orig_sha = setup_pack("scan_fail")
    (run_dir / "secret.key").write_text(FAKE_CEPHX, encoding="utf-8")
    with pytest.raises(PackError):
        pack_run(run_dir, dest, stderr=io.StringIO())
    assert _sha256_hex(dest / "RUN_PRESERVE.tar.gz") == orig_hash
    assert (dest / "SHA256SUMS").read_text() == orig_sha
    assert_no_tmp(dest)

    # SHA256SUMS is a directory
    dest, run_dir, orig_hash, _ = setup_pack("sha_dir")
    (dest / "SHA256SUMS").unlink()
    (dest / "SHA256SUMS").mkdir()
    with pytest.raises(PackError):
        pack_run(run_dir, dest, stderr=io.StringIO())
    assert _sha256_hex(dest / "RUN_PRESERVE.tar.gz") == orig_hash
    assert_no_tmp(dest)

    # SHA256SUMS unreadable (non-root only)
    if os.geteuid() != 0:
        dest, run_dir, orig_hash, orig_sha = setup_pack("sha_unreadable")
        sha_path = dest / "SHA256SUMS"
        sha_path.chmod(0o200)
        try:
            with pytest.raises(PackError):
                pack_run(run_dir, dest, stderr=io.StringIO())
        finally:
            sha_path.chmod(0o644)
        assert _sha256_hex(dest / "RUN_PRESERVE.tar.gz") == orig_hash
        assert sha_path.read_text() == orig_sha
        assert_no_tmp(dest)

    # Publish SHA256SUMS error restores old tar
    dest, run_dir, orig_hash, orig_sha = setup_pack("publish_err")
    (run_dir / "data.txt").write_text("modified\n", encoding="utf-8")

    def fail_sha_rename(src: Path, dst: Path) -> None:
        if dst.name == "SHA256SUMS":
            raise OSError("injected publish checksum error")
        os.replace(src, dst)

    with pytest.raises(PackError):
        pack_run(run_dir, dest, stderr=io.StringIO(), rename_fn=fail_sha_rename)
    assert _sha256_hex(dest / "RUN_PRESERVE.tar.gz") == orig_hash
    assert (dest / "SHA256SUMS").read_text() == orig_sha
    assert_no_tmp(dest)


def test_cli_pack_command(tmp_path: Path) -> None:
    run_dir = tmp_path / "RUN_CLI"
    run_dir.mkdir()
    (run_dir / "ok.txt").write_text("clean\n", encoding="utf-8")
    out = io.StringIO()
    err = io.StringIO()
    assert run_cli(["pack", "--evidence", str(run_dir)], stdout=out, stderr=err) == EXIT_OK
    assert "Created archive:" in out.getvalue()

    (run_dir / "bad.tar.gz").write_bytes(b"archive")
    assert run_cli(["pack", "--evidence", str(run_dir)], stdout=io.StringIO(), stderr=err) == (
        EXIT_RUNTIME
    )


def _tar_names_in_order(tar_path: Path) -> list[str]:
    with tarfile.open(tar_path, "r:gz") as tf:
        return [
            f"{m.name}/" if m.isdir() and not m.name.endswith("/") else m.name
            for m in tf.getmembers()
        ]


def test_pack_missing_dir_walk_error_and_dir_symlink(tmp_path: Path) -> None:
    # Missing run dir must fail instead of creating an empty archive.
    absent = tmp_path / "absent-run"
    with pytest.raises(PackError):
        pack_run(absent, tmp_path, stderr=io.StringIO())
    assert not (tmp_path / "absent-run.tar.gz").exists()
    assert not (tmp_path / "SHA256SUMS").exists()

    # Symlink to directory must abort pack.
    sym_run = tmp_path / "RUN_SYMLINK"
    sym_run.mkdir()
    outside = tmp_path / "outside"
    outside.mkdir()
    (outside / "data.txt").write_text("hello\n", encoding="utf-8")
    (sym_run / "linked").symlink_to(outside)
    with pytest.raises(PackError):
        pack_run(sym_run, tmp_path, stderr=io.StringIO())
    assert not (tmp_path / "RUN_SYMLINK.tar.gz").exists()

    # Unreadable subdirectory must abort pack.
    if os.geteuid() != 0:
        err_run = tmp_path / "RUN_WALK_ERR"
        sub = err_run / "sub"
        sub.mkdir(parents=True)
        (sub / "f.txt").write_text("clean\n", encoding="utf-8")
        sub.chmod(0o000)
        try:
            with pytest.raises(PackError):
                pack_run(err_run, tmp_path, stderr=io.StringIO())
        finally:
            sub.chmod(0o755)
        assert not (tmp_path / "RUN_WALK_ERR.tar.gz").exists()


def test_pack_interrupt_at_every_swap_step_preserves_old_pair(tmp_path: Path) -> None:
    def _assert_no_leftovers(dest: Path) -> None:
        leftovers = [p.name for p in dest.iterdir() if ".tmp-" in p.name or ".old-" in p.name]
        assert not leftovers, f"leftover temp/backup files: {leftovers}"

    def _assert_matching_checksum(dest: Path, tar_path: Path) -> None:
        sha_path = dest / "SHA256SUMS"
        assert tar_path.is_file() and sha_path.is_file()
        sha_lines = sha_path.read_text(encoding="utf-8").splitlines()
        actual = _sha256_hex(tar_path)
        assert sha_lines == [f"{actual}  {tar_path.name}"], (
            f"checksum mismatch: tar={actual}, SHA256SUMS={sha_lines}"
        )

    # First pack (no old pair): interrupt before and after each rename step (0=tar, 1=SHA256SUMS).
    for step_index in (0, 1):
        for timing in ("before", "after"):
            dest = tmp_path / f"first_{step_index}_{timing}"
            run_dir = dest / "RUN_SWAP"
            run_dir.mkdir(parents=True)
            (run_dir / "data.txt").write_text("v1\n", encoding="utf-8")
            calls = {"n": 0}

            def interrupt_first(
                src: Path,
                dst: Path,
                idx: int = step_index,
                when: str = timing,
                counter: dict[str, int] = calls,
            ) -> None:
                cur = counter["n"]
                counter["n"] += 1
                if cur == idx and when == "before":
                    raise KeyboardInterrupt
                os.replace(src, dst)
                if cur == idx and when == "after":
                    raise KeyboardInterrupt

            with pytest.raises(KeyboardInterrupt):
                pack_run(run_dir, dest, stderr=io.StringIO(), rename_fn=interrupt_first)

            tar_path = dest / "RUN_SWAP.tar.gz"
            sha_path = dest / "SHA256SUMS"
            if step_index == 1 and timing == "after":
                _assert_matching_checksum(dest, tar_path)
            else:
                assert not tar_path.exists(), f"orphan tar left on first pack {step_index}/{timing}"
                assert not sha_path.exists()
            _assert_no_leftovers(dest)

    # Repeated pack (old pair exists): interrupt before and after steps 0=backup, 1=tar, 2=sha.
    for step_index in (0, 1, 2):
        for timing in ("before", "after"):
            dest = tmp_path / f"repack_{step_index}_{timing}"
            run_dir = dest / "RUN_SWAP"
            run_dir.mkdir(parents=True)
            (run_dir / "data.txt").write_text("v1\n", encoding="utf-8")
            tar_path = pack_run(run_dir, dest, stderr=io.StringIO())
            old_hash = _sha256_hex(tar_path)
            old_sha = (dest / "SHA256SUMS").read_text(encoding="utf-8")

            (run_dir / "data.txt").write_text("v2-new\n", encoding="utf-8")
            calls = {"n": 0}

            def interrupt_repack(
                src: Path,
                dst: Path,
                idx: int = step_index,
                when: str = timing,
                counter: dict[str, int] = calls,
            ) -> None:
                cur = counter["n"]
                counter["n"] += 1
                if cur == idx and when == "before":
                    raise KeyboardInterrupt
                os.replace(src, dst)
                if cur == idx and when == "after":
                    raise KeyboardInterrupt

            with pytest.raises(KeyboardInterrupt):
                pack_run(run_dir, dest, stderr=io.StringIO(), rename_fn=interrupt_repack)

            _assert_matching_checksum(dest, tar_path)
            if step_index == 2 and timing == "after":
                assert _sha256_hex(tar_path) != old_hash
                assert (dest / "SHA256SUMS").read_text(encoding="utf-8") != old_sha
            else:
                assert _sha256_hex(tar_path) == old_hash
                assert (dest / "SHA256SUMS").read_text(encoding="utf-8") == old_sha
            _assert_no_leftovers(dest)


def test_runner_redacted_user_info_small_and_large_packs_cleanly(tmp_path: Path) -> None:
    import sys

    from rgw_tiering_bench.runner import Runner, RunOpts

    run_dir = tmp_path / "RUN_E2E_REDACT"
    run_dir.mkdir()
    fake_ak = "FAKEAK_E2E_987654"
    fake_sk = "fake/secret/value/e2e"
    fake_sk_esc = fake_sk.replace("/", r"\/")
    user_json = json.dumps({"keys": [{"access_key": fake_ak, "secret_key": fake_sk_esc}]})
    runner = Runner(run_dir)
    # Small (inline in transcript JSON, where inner quotes are escaped)
    small_script = run_dir / "small.py"
    small_script.write_text(f"print({user_json!r})\n", encoding="utf-8")
    runner.run("user-small", [sys.executable, str(small_script)], RunOpts(env=[f"SK={fake_sk}"]))
    # Large (> 1 MiB, written to redacted .out sidecar)
    large_script = run_dir / "large.py"
    large_script.write_text(
        f"import sys; sys.stdout.write({user_json!r} + '\\n' + 'A' * (1024 * 1024 + 64))\n",
        encoding="utf-8",
    )
    runner.run("user-large", [sys.executable, str(large_script)], RunOpts(env=[f"SK={fake_sk}"]))
    small_script.unlink()
    large_script.unlink()

    tar_path = pack_run(run_dir, tmp_path, stderr=io.StringIO())
    assert tar_path.is_file()
    with tarfile.open(tar_path, "r:gz") as tf:
        for member in tf.getmembers():
            if not member.isfile():
                continue
            fh = tf.extractfile(member)
            assert fh is not None
            data = fh.read().decode("utf-8", errors="replace")
            assert fake_ak not in data, f"access_key leaked in {member.name}"
            assert fake_sk not in data, f"secret_key leaked in {member.name}"
            assert fake_sk_esc not in data, f"escaped secret_key leaked in {member.name}"


def test_pack_walkdir_order_relative_path_and_no_abbrev(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    run_dir = tmp_path / "RUN_ORDER"
    (run_dir / "a").mkdir(parents=True)
    (run_dir / "a" / "b").write_text("ab\n", encoding="utf-8")
    (run_dir / "z").write_text("zz\n", encoding="utf-8")

    monkeypatch.chdir(tmp_path)
    out = io.StringIO()
    err = io.StringIO()
    assert run_cli(["pack", "--evidence", "RUN_ORDER"], stdout=out, stderr=err) == EXIT_OK
    assert out.getvalue().strip() == "Created archive: RUN_ORDER.tar.gz"
    assert _tar_names_in_order(tmp_path / "RUN_ORDER.tar.gz") == [
        "RUN_ORDER/a/",
        "RUN_ORDER/a/b",
        "RUN_ORDER/z",
    ]

    # Abbreviated flags must be rejected.
    from rgw_tiering_bench.config import EXIT_USAGE

    assert run_cli(["pack", "--evid", "RUN_ORDER"], stderr=io.StringIO()) == EXIT_USAGE


def test_pack_cli_sigint_aborts_without_archive(tmp_path: Path) -> None:
    import subprocess
    import sys

    run_dir = tmp_path / "RUN_SIG_PACK"
    run_dir.mkdir()
    for i in range(40):
        (run_dir / f"f{i:02d}.txt").write_text("clean line\n" * 5000, encoding="utf-8")

    # Wrapper triggers SIGINT as soon as scan_dir starts, verifying real CLI signal handling.
    runner_script = tmp_path / "run_pack_sig.py"
    runner_script.write_text(
        "import os, signal\n"
        "from rgw_tiering_bench import secret\n"
        "from rgw_tiering_bench.cli import main\n"
        "orig = secret.Scanner.scan_dir\n"
        "def hooked(self, *a, **kw):\n"
        "    os.kill(os.getpid(), signal.SIGINT)\n"
        "    return orig(self, *a, **kw)\n"
        "secret.Scanner.scan_dir = hooked\n"
        "main()\n",
        encoding="utf-8",
    )
    env = dict(os.environ)
    env["PYTHONPATH"] = str(Path(__file__).resolve().parents[1])
    res = subprocess.run(
        [sys.executable, str(runner_script), "pack", "--evidence", str(run_dir)],
        env=env,
        capture_output=True,
        text=True,
    )
    assert res.returncode == 1, f"rc={res.returncode}, stdout={res.stdout}, stderr={res.stderr}"
    assert not (tmp_path / "RUN_SIG_PACK.tar.gz").exists()
