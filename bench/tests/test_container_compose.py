# SPDX-License-Identifier: LGPL-2.1-or-later
"""Local syntax and contract tests for container build scripts, Dockerfiles, and compose files."""

from __future__ import annotations

import hashlib
import json
import os
import shutil
import subprocess
from pathlib import Path

import pytest

from rgw_tiering_bench.config import parse_lifecycle_config
from rgw_tiering_bench.container_build import (
    DEFAULT_RGW_SOCKET_PATH,
    TEST_HOOKS_MARKER,
    is_allowed_remote_root,
)
from rgw_tiering_bench.container_build import main as container_build_main
from rgw_tiering_bench.sender_config import (
    main as sender_cfg_main,
)
from rgw_tiering_bench.sender_config import (
    patch_sender_config_text,
)

_BENCH_DIR = Path(__file__).resolve().parents[1]
_REPO_ROOT = _BENCH_DIR.parent
_CONTAINER_DIR = _BENCH_DIR / "container"
_COMPOSE_DIR = _BENCH_DIR / "compose"
_REPOSITORY_URL = "https://github.com/strycks/rgw-intelligent-tiering"


def _write_exec(path: Path, body: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(body, encoding="utf-8")
    path.chmod(0o755)


def _sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def test_container_wrapper_scripts_syntax() -> None:
    for name in ("build-images.sh", "build-sender.sh", "build-on-vm.sh"):
        script = _CONTAINER_DIR / name
        res = subprocess.run(["bash", "-n", str(script)], capture_output=True, text=True)
        assert res.returncode == 0, f"bash -n failed for {name}: {res.stderr}"


def test_dockerfiles_base_user_and_release() -> None:
    expected = {
        "agent": ('ENTRYPOINT ["/opt/rgw-tiering/bin/rgw-tiering-agent"]', "libfmt9"),
        "ingress": ('ENTRYPOINT ["/opt/rgw-tiering/bin/rgw-tiering-ingress"]', "libfmt9"),
        "transitiond": (
            'ENTRYPOINT ["/opt/rgw-tier-transitiond/bin/rgw-tier-transitiond"]',
            "libcurl4t64",
        ),
    }
    for comp, (entrypoint, expected_pkg) in expected.items():
        text = (_CONTAINER_DIR / comp / "Dockerfile").read_text(encoding="utf-8")
        assert "FROM ubuntu:24.04" in text
        assert "libssl3t64" in text
        assert expected_pkg in text
        assert "USER 10001:10001" in text
        assert "LABEL io.ceph.release=v21.2.2" in text
        assert f"LABEL org.opencontainers.image.source={_REPOSITORY_URL}" in text
        assert entrypoint in text


def test_sender_config_patches_repo_lua_and_rejects_bad_inputs(tmp_path: Path) -> None:
    repo_lua = (_REPO_ROOT / "sender" / "postrequest.lua").read_text(encoding="utf-8")
    patched = patch_sender_config_text(repo_lua, "/new/mod.so", "/new/access.sock")
    assert 'native_module_path = "/new/mod.so",' in patched
    assert 'socket_path = "/new/access.sock",' in patched
    assert "max_identity_bytes = 4096," in patched

    trusted_lua = (
        'socket_path = "/outside/sock"\n'
        "-- BEGIN TRUSTED CONFIG\n"
        'local native_module_path = "/old/mod.so"\n'
        'local socket_path = "/old/sock"\n'
        "-- END TRUSTED CONFIG\n"
        'native_module_path = "/outside/mod.so"\n'
    )
    f = tmp_path / "postrequest.lua"
    f.write_text(trusted_lua, encoding="utf-8")
    assert sender_cfg_main([str(f), "/new/mod.so", "/new/sock"]) == 0
    out = f.read_text(encoding="utf-8")
    assert 'local native_module_path = "/new/mod.so"' in out
    assert 'local socket_path = "/new/sock"' in out
    assert 'socket_path = "/outside/sock"' in out
    assert 'native_module_path = "/outside/mod.so"' in out

    dup_lua = (
        "-- BEGIN TRUSTED CONFIG\n"
        'native_module_path = "/a.so"\n'
        'native_module_path = "/b.so"\n'
        'socket_path = "/s.sock"\n'
        "-- END TRUSTED CONFIG\n"
    )
    f.write_text(dup_lua, encoding="utf-8")
    assert sender_cfg_main([str(f), "/new/mod.so", "/new/sock"]) == 1

    f.write_text(trusted_lua, encoding="utf-8")
    assert sender_cfg_main([str(f), '/bad"path.so', "/new/sock"]) == 2
    assert sender_cfg_main([str(f), "relative/path.so", "/new/sock"]) == 2


def test_is_allowed_remote_root_and_host_required() -> None:
    assert is_allowed_remote_root("/scratch/bench-images")
    assert is_allowed_remote_root("/scratch/bench-images/run1")
    assert is_allowed_remote_root("/scratch/bench")
    assert is_allowed_remote_root("/scratch/bench/run1")
    assert is_allowed_remote_root("/scratch/bench-lifecycle")
    assert is_allowed_remote_root("/scratch/bench-lifecycle/run2")
    assert not is_allowed_remote_root("/scratch/bench2")
    assert not is_allowed_remote_root("/tmp/bench")
    # --host must be required (no default internal hostname).
    assert container_build_main(["remote", "--baseline", "HEAD"]) == 2


def test_build_images_out_guard_leaves_existing_files_untouched(tmp_path: Path) -> None:
    out_dir = tmp_path / "out"
    out_dir.mkdir()
    bait = out_dir / "bait.txt"
    bait.write_text("keep-me", encoding="utf-8")
    before = _sha256(bait)

    env = {"PATH": os.environ.get("PATH", "")}
    res = subprocess.run(
        [
            "bash",
            str(_CONTAINER_DIR / "build-images.sh"),
            "--src",
            str(tmp_path),
            "--revision",
            "0" * 40,
            "--out",
            str(out_dir),
        ],
        env=env,
        capture_output=True,
        text=True,
    )
    assert res.returncode != 0
    assert "not empty" in (res.stdout + res.stderr).lower()
    assert _sha256(bait) == before


def test_build_images_skip_sender_and_testhooks_guard(tmp_path: Path) -> None:
    fake_bin = tmp_path / "fakebin"
    _write_exec(
        fake_bin / "cmake",
        "#!/usr/bin/env bash\n"
        'build_dir=""\n'
        'prev=""\n'
        'for a in "$@"; do\n'
        '  if [[ "$prev" == "-B" ]]; then build_dir="$a"; fi\n'
        '  if [[ "$prev" == "--build" ]]; then\n'
        '    mkdir -p "$a/agent" "$a/ingress"\n'
        '    printf "agent-bin\\n" > "$a/agent/rgw-tiering-agent"\n'
        '    printf "ingress-bin\\n" > "$a/ingress/rgw-tiering-ingress"\n'
        '    chmod +x "$a/agent/rgw-tiering-agent" "$a/ingress/rgw-tiering-ingress"\n'
        "    exit 0\n"
        "  fi\n"
        '  prev="$a"\n'
        "done\n"
        '[[ -n "$build_dir" ]] && mkdir -p "$build_dir"\n'
        "exit 0\n",
    )
    _write_exec(fake_bin / "ninja", "#!/bin/sh\necho ninja-ok\nexit 0\n")
    _write_exec(fake_bin / "strip", "#!/bin/sh\nexit 0\n")
    _write_exec(
        fake_bin / "docker",
        "#!/usr/bin/env bash\n"
        'case "$1" in\n'
        '  --version) echo "Docker version 27.0.0, build test" ;;\n'
        '  build) echo "built" ;;\n'
        '  run) echo "libc.so.6 => /lib64/libc.so.6 (0x1000)" ;;\n'
        '  save) printf "fake-image-tar" ;;\n'
        '  inspect) case "$2" in *Id*) echo "sha256:abc123" ;; *Size*) echo "4096" ;; esac ;;\n'
        "esac\n",
    )

    ceph_build = tmp_path / "ceph-build"
    (ceph_build / "bin").mkdir(parents=True)
    (ceph_build / "lib").mkdir(parents=True)
    trans_bin = ceph_build / "bin" / "rgw-tier-transitiond"
    trans_bin.write_bytes(b"transitiond-clean")
    trans_bin.chmod(0o755)
    (ceph_build / "lib" / "librados.so.2").write_bytes(b"librados")
    (ceph_build / "lib" / "libceph-common.so.2").write_bytes(b"libcommon")

    ceph_src = tmp_path / "ceph-src"
    (ceph_src / "src" / "include").mkdir(parents=True)

    src_dir = tmp_path / "src"
    for comp in ("agent", "ingress", "transitiond"):
        dst = src_dir / "bench" / "container" / comp
        dst.mkdir(parents=True)
        shutil.copy2(_CONTAINER_DIR / comp / "Dockerfile", dst / "Dockerfile")
    inject_cmake = src_dir / "transitiond" / "cmake" / "InjectIntoCeph.cmake"
    inject_cmake.parent.mkdir(parents=True)
    inject_cmake.write_text("#\n", encoding="utf-8")
    (ceph_build / "CMakeCache.txt").write_text(
        f"CMAKE_PROJECT_ceph_INCLUDE:FILEPATH={inject_cmake}\n",
        encoding="utf-8",
    )

    env = dict(os.environ)
    env["PATH"] = f"{fake_bin}:{env.get('PATH', '')}"

    out_dir = tmp_path / "out_skip"
    res = subprocess.run(
        [
            "bash",
            str(_CONTAINER_DIR / "build-images.sh"),
            "--src",
            str(src_dir),
            "--revision",
            "a" * 40,
            "--out",
            str(out_dir),
            "--ceph-build",
            str(ceph_build),
            "--ceph-source",
            str(ceph_src),
            "--skip-sender",
        ],
        env=env,
        capture_output=True,
        text=True,
    )
    assert res.returncode == 0, res.stderr
    prov = json.loads((out_dir / "provenance.json").read_text(encoding="utf-8"))
    assert prov["sender_skipped"] is True
    assert prov["sender"] is None
    assert prov["tag"] == "aaaaaaa"
    sha_text = (out_dir / "SHA256SUMS").read_text(encoding="utf-8")
    assert "images/" in sha_text
    assert "sender/" not in sha_text

    # Test-hooks marker in transitiond must be refused.
    trans_bin.write_bytes(b"binary with " + TEST_HOOKS_MARKER)
    out_hooks = tmp_path / "out_hooks"
    res_hooks = subprocess.run(
        [
            "bash",
            str(_CONTAINER_DIR / "build-images.sh"),
            "--src",
            str(src_dir),
            "--revision",
            "a" * 40,
            "--out",
            str(out_hooks),
            "--ceph-build",
            str(ceph_build),
            "--ceph-source",
            str(ceph_src),
            "--skip-sender",
        ],
        env=env,
        capture_output=True,
        text=True,
    )
    assert res_hooks.returncode != 0
    assert "test hooks" in res_hooks.stderr.lower()
    assert not (out_hooks / "provenance.json").exists()


def test_build_sender_with_fake_docker(tmp_path: Path) -> None:
    src_dir = tmp_path / "src"
    (src_dir / "sender").mkdir(parents=True)
    shutil.copy2(_REPO_ROOT / "sender" / "postrequest.lua", src_dir / "sender" / "postrequest.lua")

    marker = tmp_path / "docker-called"
    fake_bin = tmp_path / "fakebin"
    _write_exec(
        fake_bin / "docker",
        "#!/usr/bin/env bash\n"
        "set -euo pipefail\n"
        f'touch "{marker}"\n'
        'out_mount=""\n'
        'for arg in "$@"; do\n'
        '  if [[ "$arg" == *":/out"* ]]; then out_mount="${arg%%:/out*}"; break; fi\n'
        "done\n"
        'touch "${out_mount}/rgw_tiering_sender.so" "${out_mount}/build-env.txt"\n'
        'if [[ "${FAKE_CORRUPT_STRIP:-false}" == "true" ]]; then\n'
        '  echo "bad" > "${out_mount}/strip.json"\n'
        "else\n"
        '  echo \'{"size_before":10,"sha256_before":"aa","size_after":5,"sha256_after":"bb"}\' '
        '> "${out_mount}/strip.json"\n'
        "fi\n",
    )
    env = dict(os.environ)
    env["PATH"] = f"{fake_bin}:{env.get('PATH', '')}"

    # 1. Invalid socket path with quote -> exit 2, docker NOT called
    bad_out = tmp_path / "bad_out"
    res = subprocess.run(
        [
            "bash",
            str(_CONTAINER_DIR / "build-sender.sh"),
            "--src",
            str(src_dir),
            "--out",
            str(bad_out),
            "--rgw-socket-path",
            '/bad"sock',
        ],
        env=env,
        capture_output=True,
        text=True,
    )
    assert res.returncode == 2
    assert not marker.exists()

    # 2. Non-empty --out -> exit 1, bait unchanged
    nonempty = tmp_path / "nonempty"
    nonempty.mkdir()
    bait = nonempty / "bait.txt"
    bait.write_text("stay", encoding="utf-8")
    before = _sha256(bait)
    res_ne = subprocess.run(
        [
            "bash",
            str(_CONTAINER_DIR / "build-sender.sh"),
            "--src",
            str(src_dir),
            "--out",
            str(nonempty),
        ],
        env=env,
        capture_output=True,
        text=True,
    )
    assert res_ne.returncode == 1
    assert _sha256(bait) == before

    # 3. Success -> exactly 4 files, lua patched, no .sender.tmp.* left
    work = tmp_path / "ok"
    work.mkdir()
    out_ok = work / "sender"
    res_ok = subprocess.run(
        [
            "bash",
            str(_CONTAINER_DIR / "build-sender.sh"),
            "--src",
            str(src_dir),
            "--out",
            str(out_ok),
            "--rgw-socket-path",
            "/run/custom/access.sock",
        ],
        env=env,
        capture_output=True,
        text=True,
    )
    assert res_ok.returncode == 0, res_ok.stderr
    assert sorted(p.name for p in out_ok.iterdir()) == [
        "build-env.txt",
        "postrequest.lua",
        "rgw_tiering_sender.so",
        "strip.json",
    ]
    assert 'socket_path = "/run/custom/access.sock",' in (out_ok / "postrequest.lua").read_text(
        encoding="utf-8"
    )
    assert not any(p.name.startswith(".sender.tmp.") for p in work.iterdir())

    # 4. Corrupt strip.json -> exit != 0, --out not created
    out_bad = tmp_path / "corrupt" / "sender"
    env_bad = dict(env, FAKE_CORRUPT_STRIP="true")
    res_bad = subprocess.run(
        [
            "bash",
            str(_CONTAINER_DIR / "build-sender.sh"),
            "--src",
            str(src_dir),
            "--out",
            str(out_bad),
        ],
        env=env_bad,
        capture_output=True,
        text=True,
    )
    assert res_bad.returncode != 0
    assert not out_bad.exists()


def test_compose_configs_mounts_and_log_limits() -> None:
    cfg_dir = _COMPOSE_DIR / "config"
    agent_cfg = json.loads((cfg_dir / "agent.json").read_text(encoding="utf-8"))
    ingress_cfg = json.loads((cfg_dir / "ingress.json").read_text(encoding="utf-8"))
    trans_cfg = json.loads((cfg_dir / "transitiond.json").read_text(encoding="utf-8"))

    agent_tiers = {t["storage_class"] for t in agent_cfg["policy"]["tiers"]}
    assert agent_tiers == set(trans_cfg["allowed_storage_classes"])
    assert trans_cfg["worker_threads"] >= agent_cfg["worker_count"]
    assert agent_cfg["transition_socket"] == trans_cfg["socket_path"]
    assert ingress_cfg["socket_path"] == DEFAULT_RGW_SOCKET_PATH

    ids = [
        line.strip()
        for line in (cfg_dir / "ingress-ids").read_text(encoding="utf-8").splitlines()
        if line.strip()
    ]
    assert ids
    for item in ids:
        assert item.isdigit() and not item.startswith("0")
        assert 1 <= int(item) <= 4_294_967_295

    compose_text = (_COMPOSE_DIR / "compose.yaml").read_text(encoding="utf-8")
    assert (
        "${AGENT_CONFIG_FILE:-./config/agent.json}:/etc/rgw-tiering/agent.json:ro" in compose_text
    )
    assert compose_text.count("driver: json-file") == 3
    assert compose_text.count('max-size: "256m"') == 3
    assert compose_text.count('max-file: "4"') == 3

    def _is_covered(path_str: str) -> bool:
        p = Path(path_str)
        while str(p) not in ("", "/", "."):
            if f":{p}" in compose_text:
                return True
            p = p.parent
        return False

    for path_val in (
        agent_cfg["ceph_conf"],
        agent_cfg["keyring_path"],
        agent_cfg["ingress_ids_file"],
        agent_cfg["transition_socket"],
        trans_cfg["ceph_conf"],
        trans_cfg["keyring_path"],
        trans_cfg["socket_path"],
        trans_cfg["lock_path"],
        trans_cfg["admin_socket_path"],
        ingress_cfg["ceph_conf"],
        ingress_cfg["keyring_path"],
        ingress_cfg["ingress_id_file"],
        ingress_cfg["socket_path"],
        ingress_cfg["lock_path"],
    ):
        assert _is_covered(path_val), f"{path_val} not covered by compose.yaml mounts"

    # Validate lifecycle.json with the repo's strict parser.
    lc_raw = (cfg_dir / "lifecycle.json").read_bytes()
    lc = parse_lifecycle_config(lc_raw, ["STANDARD", "COLD"], "COLD")
    assert lc.id
    assert len(lc.transitions) == 1

    # Basic syntax checks on vstart override and env.example
    vstart_text = (_COMPOSE_DIR / "compose.vstart.yaml").read_text(encoding="utf-8")
    assert vstart_text.count("network_mode: host") == 3
    env_example = (_COMPOSE_DIR / "env.example").read_text(encoding="utf-8")
    for key in ("TAG=", "CEPH_CONF=", "AGENT_KEYRING=", "INGRESS_KEYRING=", "TRANSITIOND_KEYRING="):
        assert key in env_example


def test_find_transitiond_requires_exactly_one_and_checks_cmake_cache(tmp_path: Path) -> None:
    import pytest

    from rgw_tiering_bench.container_build import (
        _find_transitiond,
        build_images,
    )

    ceph_build = tmp_path / "ceph-build"
    (ceph_build / "bin").mkdir(parents=True)
    (ceph_build / "rgw-tier-transitiond").mkdir(parents=True)
    (ceph_build / "lib").mkdir(parents=True)
    (ceph_build / "lib" / "librados.so.2").write_bytes(b"librados")
    (ceph_build / "lib" / "libceph-common.so.2").write_bytes(b"libcommon")

    # 0 candidates -> error
    with pytest.raises(RuntimeError, match="cannot find rgw-tier-transitiond"):
        _find_transitiond(ceph_build)

    # 2 candidates -> error
    b1 = ceph_build / "rgw-tier-transitiond" / "rgw-tier-transitiond"
    b2 = ceph_build / "bin" / "rgw-tier-transitiond"
    b1.write_bytes(b"old")
    b2.write_bytes(b"new")
    with pytest.raises(RuntimeError, match=r"multiple|candidates"):
        _find_transitiond(ceph_build)

    # Exactly 1 candidate -> OK
    b1.unlink()
    assert _find_transitiond(ceph_build) == b2

    # Missing or mismatched CMakeCache.txt must stop ninja build.
    src_dir = tmp_path / "src"
    for comp in ("agent", "ingress", "transitiond"):
        dst = src_dir / "bench" / "container" / comp
        dst.mkdir(parents=True)
        shutil.copy2(_CONTAINER_DIR / comp / "Dockerfile", dst / "Dockerfile")
    (src_dir / "transitiond" / "cmake").mkdir(parents=True)
    (src_dir / "transitiond" / "cmake" / "InjectIntoCeph.cmake").write_text("#\n", encoding="utf-8")

    ceph_src = tmp_path / "ceph-src"
    (ceph_src / "src" / "include").mkdir(parents=True)
    (ceph_build / "CMakeCache.txt").write_text(
        "CMAKE_PROJECT_ceph_INCLUDE:FILEPATH=/other/transitiond/cmake/InjectIntoCeph.cmake\n",
        encoding="utf-8",
    )

    fake_bin = tmp_path / "fakebin"
    _write_exec(fake_bin / "cmake", "#!/bin/sh\nexit 0\n")
    _write_exec(fake_bin / "ninja", "#!/bin/sh\nexit 0\n")
    orig_path = os.environ.get("PATH", "")
    os.environ["PATH"] = f"{fake_bin}:{orig_path}"
    try:
        with pytest.raises(RuntimeError, match="CMakeCache"):
            build_images(
                src_dir=src_dir,
                revision="b" * 40,
                out_dir=tmp_path / "out_bad_cache",
                ceph_build=ceph_build,
                ceph_source=ceph_src,
                skip_sender=True,
            )
    finally:
        os.environ["PATH"] = orig_path


def test_save_image_gzip_is_atomic_on_failure(tmp_path: Path) -> None:
    import pytest

    from rgw_tiering_bench.container_build import _save_image_gzip

    fake_bin = tmp_path / "fakebin"
    _write_exec(
        fake_bin / "docker",
        "#!/usr/bin/env bash\n"
        'if [[ "$1" == "save" ]]; then printf "partial-tar-data"; exit 1; fi\n'
        "exit 0\n",
    )
    orig_path = os.environ.get("PATH", "")
    os.environ["PATH"] = f"{fake_bin}:{orig_path}"
    tar_path = tmp_path / "image.tar.gz"
    try:
        with pytest.raises(RuntimeError, match="docker save"):
            _save_image_gzip("fake:tag", tar_path)
    finally:
        os.environ["PATH"] = orig_path
    assert not tar_path.exists()
    assert not [p for p in tmp_path.iterdir() if ".tmp-" in p.name]


def test_sender_config_rejects_concatenation_and_duplicate_blocks(tmp_path: Path) -> None:
    import pytest

    concat_lua = (
        "local cfg = {\n"
        '  native_module_path = "/old/mod.so",\n'
        '  socket_path = "/old" .. ".old",\n'
        "}\n"
    )
    with pytest.raises(RuntimeError, match="string"):
        patch_sender_config_text(concat_lua, "/new/mod.so", "/new/sock")

    two_blocks = (
        "local cfg = {\n"
        '  native_module_path = "/a/mod.so",\n'
        '  socket_path = "/a/sock",\n'
        "}\n"
        "local cfg = {\n"
        '  native_module_path = "/b/mod.so",\n'
        '  socket_path = "/b/sock",\n'
        "}\n"
    )
    with pytest.raises(RuntimeError, match="exactly 1"):
        patch_sender_config_text(two_blocks, "/new/mod.so", "/new/sock")

    # If lua is installed, verify patch_sender_config_file checks syntax with lua.
    f = tmp_path / "bad_syntax.lua"
    f.write_text(
        "local cfg = {\n"
        '  native_module_path = "/a/mod.so",\n'
        '  socket_path = "/a/sock",\n'
        "}\n"
        "this is invalid lua syntax !!!\n",
        encoding="utf-8",
    )
    if shutil.which("lua"):
        assert sender_cfg_main([str(f), "/new/mod.so", "/new/sock"]) == 1


def test_cmake_cache_rejects_unused_project_include(tmp_path: Path) -> None:
    import pytest

    from rgw_tiering_bench.container_build import _verify_ceph_build_transitiond_source

    src_dir = tmp_path / "src"
    inject = src_dir / "transitiond" / "cmake" / "InjectIntoCeph.cmake"
    inject.parent.mkdir(parents=True)
    inject.write_text("#\n", encoding="utf-8")
    ceph_build = tmp_path / "ceph-build"
    ceph_build.mkdir()

    # Unused project pointing at synced source while ceph points elsewhere -> must fail.
    (ceph_build / "CMakeCache.txt").write_text(
        "CMAKE_PROJECT_ceph_INCLUDE:FILEPATH=/elsewhere/InjectIntoCeph.cmake\n"
        f"CMAKE_PROJECT_unused_INCLUDE:FILEPATH={inject}\n",
        encoding="utf-8",
    )
    with pytest.raises(RuntimeError, match="CMAKE_PROJECT_ceph_INCLUDE"):
        _verify_ceph_build_transitiond_source(ceph_build, src_dir)

    # Exact CMAKE_PROJECT_ceph_INCLUDE with any type suffix -> passes.
    for suffix in (":FILEPATH", ":STRING", ""):
        (ceph_build / "CMakeCache.txt").write_text(
            f"CMAKE_PROJECT_ceph_INCLUDE{suffix}={inject}\n",
            encoding="utf-8",
        )
        _verify_ceph_build_transitiond_source(ceph_build, src_dir)


def test_sender_config_validates_unreplaced_key_and_does_not_execute_lua(tmp_path: Path) -> None:
    import pytest

    # Unreplaced socket_path ("-") with concatenation must still be rejected.
    bad_unreplaced = (
        "local cfg = {\n"
        '  native_module_path = "/old/mod.so",\n'
        '  socket_path = "/old" .. ".old",\n'
        "}\n"
    )
    with pytest.raises(RuntimeError, match="string"):
        patch_sender_config_text(bad_unreplaced, "/new/mod.so", "-")

    # Valid Lua containing error("ran") must pass syntax check without executing.
    f = tmp_path / "no_exec.lua"
    f.write_text(
        "local cfg = {\n"
        '  native_module_path = "/old/mod.so",\n'
        '  socket_path = "/old/sock",\n'
        "}\n"
        'error("ran")\n',
        encoding="utf-8",
    )
    assert sender_cfg_main([str(f), "/new/mod.so", "/new/sock"]) == 0


def test_save_image_gzip_is_deterministic_across_pids(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    from rgw_tiering_bench.container_build import _save_image_gzip

    fake_bin = tmp_path / "fakebin"
    _write_exec(
        fake_bin / "docker",
        "#!/usr/bin/env bash\n"
        'case "$1" in\n'
        '  save) printf "identical-tar-bytes" ;;\n'
        '  inspect) case "$2" in *Id*) echo "sha256:abc" ;; *Size*) echo "19" ;; esac ;;\n'
        "esac\n",
    )
    monkeypatch.setenv("PATH", f"{fake_bin}:{os.environ.get('PATH', '')}")

    monkeypatch.setattr(os, "getpid", lambda: 111)
    _, _, sha1, _ = _save_image_gzip("fake:tag", tmp_path / "a.tar.gz")
    monkeypatch.setattr(os, "getpid", lambda: 222)
    _, _, sha2, _ = _save_image_gzip("fake:tag", tmp_path / "b.tar.gz")
    assert sha1 == sha2


def test_compose_configs_use_deployment_storage_classes() -> None:
    cfg_dir = _COMPOSE_DIR / "config"
    agent = json.loads((cfg_dir / "agent.json").read_text(encoding="utf-8"))
    transitiond = json.loads((cfg_dir / "transitiond.json").read_text(encoding="utf-8"))
    ingress = json.loads((cfg_dir / "ingress.json").read_text(encoding="utf-8"))

    tiers = agent["policy"]["tiers"]
    agent_classes = [t["storage_class"] for t in tiers]
    assert agent_classes == ["STANDARD", "COLD"]
    assert tiers[-1]["min_score"] == 0.0
    assert transitiond["allowed_storage_classes"] == agent_classes
    assert transitiond["worker_threads"] >= agent["worker_count"]
    assert ingress["socket_path"] == DEFAULT_RGW_SOCKET_PATH
    assert agent["transition_socket"] == transitiond["socket_path"]
