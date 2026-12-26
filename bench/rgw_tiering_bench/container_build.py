# SPDX-License-Identifier: LGPL-2.1-or-later
"""Container image, sender module, remote build, SHA256SUMS, and provenance builder."""

from __future__ import annotations

import argparse
import gzip
import hashlib
import json
import os
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
from collections.abc import Sequence
from pathlib import Path
from typing import Any

from .sender_config import patch_sender_config_file, validate_lua_path

DEFAULT_CEPH_BUILD = "/scratch/ceph-v21/build"
DEFAULT_CEPH_SOURCE = "/scratch/ceph-v21/src"
DEFAULT_CEPH_IMAGE = "quay.io/ceph/ceph:v21.2.2"
DEFAULT_RGW_SOCKET_PATH = "/run/rgw-tiering-ingress/access.sock"
DEFAULT_RGW_MODULE_PATH = "/opt/rgw-tiering/sender/rgw_tiering_sender.so"
DEFAULT_REMOTE_ROOT = "/scratch/bench-images"
TEST_HOOKS_MARKER = b"RGW_TIER_TRANSITIOND_TEST_HOOKS_BUILD"

_REV_RE = re.compile(r"^[0-9a-fA-F]{40}$")
_STRIP_KEYS = ("size_before", "sha256_before", "size_after", "sha256_after")
_COMPONENT_DIRS = ("core", "algo", "agent", "ingress", "transitiond", "sender")
_SENDER_FILES = ("rgw_tiering_sender.so", "postrequest.lua", "build-env.txt", "strip.json")
_ALLOWED_REMOTE_ROOTS = ("/scratch/bench-images", "/scratch/bench", "/scratch/bench-lifecycle")


def _atomic_write_json(path: Path, obj: dict[str, Any]) -> None:
    """Write formatted JSON atomically using a temp file in the same directory."""
    payload = (json.dumps(obj, indent=2, ensure_ascii=False) + "\n").encode("utf-8")
    path.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp_name = tempfile.mkstemp(prefix=f".{path.name}.tmp-", dir=path.parent)
    tmp_path = Path(tmp_name)
    try:
        try:
            view = memoryview(payload)
            written = 0
            while written < len(view):
                n = os.write(fd, view[written:])
                if n <= 0:
                    raise OSError("short write")
                written += n
        finally:
            os.close(fd)
        os.replace(tmp_path, path)
    except BaseException:
        tmp_path.unlink(missing_ok=True)
        raise


def _file_stats(path: Path) -> tuple[int, str]:
    digest = hashlib.sha256()
    size = 0
    with path.open("rb") as f:
        while chunk := f.read(1024 * 1024):
            digest.update(chunk)
            size += len(chunk)
    return size, digest.hexdigest()


def _check_empty_out_dir(out_dir: Path) -> None:
    if out_dir.exists():
        if not out_dir.is_dir():
            raise RuntimeError(f"--out path exists and is not a directory: {out_dir}")
        if any(out_dir.iterdir()):
            raise RuntimeError(f"Output directory {out_dir} exists and is not empty")


def _run(
    argv: Sequence[str],
    *,
    cwd: Path | None = None,
    env: dict[str, str] | None = None,
    capture: bool = False,
) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        list(argv),
        cwd=cwd,
        env=env,
        check=True,
        text=True,
        capture_output=capture,
    )


def _validate_strip_json(path: Path) -> dict[str, Any]:
    data = json.loads(path.read_text(encoding="utf-8"))
    if not isinstance(data, dict):
        raise RuntimeError(f"{path}: expected JSON object")
    for key in _STRIP_KEYS:
        if key not in data:
            raise RuntimeError(f"{path}: missing required key {key!r}")
    return data


def _build_provenance(
    *,
    revision: str,
    tag: str,
    baseline: str,
    component_diff_empty: bool,
    bench_uncommitted: bool,
    python_version: str,
    docker_version: str,
    ceph_build_path: str,
    build_image: str,
    sender_image: str,
    skip_sender: bool,
    artifacts: dict[str, dict[str, int | str]],
    images: dict[str, dict[str, int | str]],
    sender_info: dict[str, Any] | None,
) -> dict[str, Any]:
    return {
        "revision": revision,
        "tag": tag,
        "baseline": baseline,
        "component_diff_empty": component_diff_empty,
        "bench_tree_uncommitted": bench_uncommitted,
        "python_version": python_version,
        "docker_version": docker_version,
        "ceph_build_path": ceph_build_path,
        "build_image": build_image or None,
        "sender_image": None if skip_sender else sender_image,
        "sender_skipped": skip_sender,
        "artifacts": artifacts,
        "images": images,
        "sender": sender_info,
    }


def _find_transitiond(ceph_build: Path) -> Path:
    candidates = (
        ceph_build / "rgw-tier-transitiond" / "rgw-tier-transitiond",
        ceph_build / "bin" / "rgw-tier-transitiond",
    )
    found = [path for path in candidates if path.is_file()]
    if not found:
        raise RuntimeError(f"cannot find rgw-tier-transitiond in {ceph_build}")
    if len(found) > 1:
        joined = ", ".join(str(p) for p in found)
        raise RuntimeError(
            f"multiple rgw-tier-transitiond candidates found in {ceph_build}: {joined}"
        )
    return found[0]


def _verify_ceph_build_transitiond_source(ceph_build: Path, src_dir: Path) -> None:
    cache_path = ceph_build / "CMakeCache.txt"
    if not cache_path.is_file():
        raise RuntimeError(f"missing CMakeCache.txt in Ceph build tree: {cache_path}")
    expected = (src_dir / "transitiond" / "cmake" / "InjectIntoCeph.cmake").resolve()
    include_vals: list[str] = []
    for line in cache_path.read_text(encoding="utf-8", errors="replace").splitlines():
        if line.startswith(("#", "//")) or "=" not in line:
            continue
        raw_key, val = line.split("=", 1)
        key = raw_key.split(":", 1)[0].strip()
        if key == "CMAKE_PROJECT_ceph_INCLUDE" and val.strip():
            include_vals.append(val.strip())
    if len(include_vals) == 1 and Path(include_vals[0]).resolve() == expected:
        return
    raise RuntimeError(
        f"CMakeCache.txt CMAKE_PROJECT_ceph_INCLUDE in {ceph_build} does not point at synced "
        f"transitiond source {expected} (found: {include_vals})"
    )


def _write_sha256sums(out_dir: Path, include_sender: bool) -> None:
    dirs = ["images", *(["sender"] if include_sender else [])]
    lines: list[str] = []
    for name in dirs:
        target = out_dir / name
        if not target.is_dir():
            raise RuntimeError(f"required output directory missing for checksum: {target}")
        for path in sorted(target.rglob("*")):
            if not path.is_file() or path.name.endswith(".ldd.txt"):
                continue
            _, sha = _file_stats(path)
            rel = path.relative_to(out_dir).as_posix()
            lines.append(f"{sha}  {rel}")
    lines.sort()
    (out_dir / "SHA256SUMS").write_text("\n".join(lines) + "\n", encoding="utf-8")


def _strip_and_record(
    path: Path, *, build_image: str = "", cpuset_cpus: str = ""
) -> dict[str, int | str]:
    size_before, sha_before = _file_stats(path)
    if build_image:
        uid, gid = os.getuid(), os.getgid()
        cmd = ["docker", "run", "--rm", "-u", f"{uid}:{gid}"]
        if cpuset_cpus:
            cmd.extend(["--cpuset-cpus", cpuset_cpus])
        cmd.extend(
            [
                "-v",
                f"{path.parent}:/work",
                build_image,
                "strip",
                "--strip-unneeded",
                f"/work/{path.name}",
            ]
        )
        _run(cmd)
    else:
        _run(["strip", "--strip-unneeded", str(path)])
    size_after, sha_after = _file_stats(path)
    return {
        "size_before": size_before,
        "sha256_before": sha_before,
        "size_after": size_after,
        "sha256_after": sha_after,
    }


def _cpuset_args(cpuset_cpus: str) -> list[str]:
    return ["--cpuset-cpus", cpuset_cpus] if cpuset_cpus else []


def build_sender(
    *,
    src_dir: Path,
    out_dir: Path,
    rgw_module_path: str = "",
    rgw_socket_path: str = "",
    ceph_image: str = DEFAULT_CEPH_IMAGE,
    cpuset_cpus: str = "",
) -> None:
    """Build rgw_tiering_sender.so inside the Rocky 10 Ceph image and patch postrequest.lua."""
    if rgw_module_path:
        validate_lua_path("--rgw-module-path", rgw_module_path)
    if rgw_socket_path:
        validate_lua_path("--rgw-socket-path", rgw_socket_path)
    _check_empty_out_dir(out_dir)

    if not src_dir.is_dir():
        raise RuntimeError(f"source directory not found: {src_dir}")
    sender_src = src_dir.resolve() / "sender"
    if not sender_src.is_dir():
        raise RuntimeError(f"sender source directory not found: {sender_src}")

    out_abs = out_dir.resolve()
    out_abs.parent.mkdir(parents=True, exist_ok=True)
    tmp_out = out_abs.parent / f".sender.tmp.{os.getpid()}"
    if tmp_out.exists():
        shutil.rmtree(tmp_out)
    tmp_out.mkdir(parents=True)

    try:
        uid, gid = os.getuid(), os.getgid()
        inner = (
            "dnf -y --setopt=install_weak_deps=False install "
            "gcc lua lua-devel pkgconf-pkg-config >/dev/null 2>&1 && "
            "mkdir -p /tmp/build && "
            "cflags=$(pkg-config --cflags lua) && "
            "gcc -O2 -shared -fPIC -std=c11 -Wall -Wextra -Werror -fvisibility=hidden "
            "$cflags /workspace/sender/rgw_tiering_sender.c /workspace/sender/access_wire.c "
            "-o /tmp/build/rgw_tiering_sender.so && "
            "size_before=$(stat -c%s /tmp/build/rgw_tiering_sender.so) && "
            "sha_before=$(sha256sum /tmp/build/rgw_tiering_sender.so | awk '{print $1}') && "
            "strip --strip-unneeded /tmp/build/rgw_tiering_sender.so && "
            "size_after=$(stat -c%s /tmp/build/rgw_tiering_sender.so) && "
            "sha_after=$(sha256sum /tmp/build/rgw_tiering_sender.so | awk '{print $1}') && "
            "lua -e 'local fn, err = package.loadlib("
            '"/tmp/build/rgw_tiering_sender.so", "luaopen_rgw_tiering_sender"); '
            'assert(fn, err); assert(type(fn().record_access) == "function")\' && '
            'printf \'{"size_before":%s,"sha256_before":"%s",'
            '"size_after":%s,"sha256_after":"%s"}\\n\' '
            '"$size_before" "$sha_before" "$size_after" "$sha_after" > /out/strip.json && '
            "cp /tmp/build/rgw_tiering_sender.so /out/rgw_tiering_sender.so && "
            "{ cat /etc/redhat-release; lua -v; rpm -q glibc; } > /out/build-env.txt && "
            f"chown -R {uid}:{gid} /out"
        )
        _run(
            [
                "docker",
                "run",
                "--rm",
                *_cpuset_args(cpuset_cpus),
                "-v",
                f"{sender_src}:/workspace/sender:ro",
                "-v",
                f"{tmp_out}:/out",
                ceph_image,
                "bash",
                "-euo",
                "pipefail",
                "-c",
                inner,
            ]
        )

        lua_dst = tmp_out / "postrequest.lua"
        shutil.copy2(sender_src / "postrequest.lua", lua_dst)
        patch_sender_config_file(
            lua_dst,
            rgw_module_path or "-",
            rgw_socket_path or "-",
        )

        for name in _SENDER_FILES:
            if not (tmp_out / name).is_file():
                raise RuntimeError(f"missing expected sender artifact: {name}")
        _validate_strip_json(tmp_out / "strip.json")

        if out_abs.exists():
            out_abs.rmdir()
        tmp_out.rename(out_abs)
    except BaseException:
        if tmp_out.exists():
            shutil.rmtree(tmp_out, ignore_errors=True)
        raise


def _save_image_gzip(image: str, tar_gz_path: Path) -> tuple[str, int, str, int]:
    tmp_tar = tar_gz_path.parent / f".{tar_gz_path.name}.tmp-{os.getpid()}"
    tmp_tar.unlink(missing_ok=True)
    proc = subprocess.Popen(["docker", "save", image], stdout=subprocess.PIPE)
    assert proc.stdout is not None
    try:
        try:
            with (
                tmp_tar.open("wb") as raw_f,
                gzip.GzipFile(filename="", fileobj=raw_f, mode="wb", mtime=0) as gz,
            ):
                shutil.copyfileobj(proc.stdout, gz)
        finally:
            proc.stdout.close()
        ret = proc.wait()
        if ret != 0:
            raise RuntimeError(f"docker save {image} failed with exit code {ret}")
        os.replace(tmp_tar, tar_gz_path)
    except BaseException:
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=2.0)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
        tmp_tar.unlink(missing_ok=True)
        raise
    img_id = _run(["docker", "inspect", "--format={{.Id}}", image], capture=True).stdout.strip()
    img_size = int(
        _run(["docker", "inspect", "--format={{.Size}}", image], capture=True).stdout.strip()
    )
    tar_size, tar_sha = _file_stats(tar_gz_path)
    return img_id, img_size, tar_sha, tar_size


def _build_agent_and_ingress(
    *,
    src_abs: Path,
    cpp_build: Path,
    ceph_build_abs: Path,
    ceph_src_abs: Path,
    build_image: str,
    cpuset_cpus: str,
    build_jobs: int,
) -> None:
    cpp_build.mkdir(parents=True, exist_ok=True)
    jobs_arg = ["-j", str(build_jobs)] if build_jobs > 0 else []
    if build_image:
        uid, gid = os.getuid(), os.getgid()
        jobs_flag = f"-j {build_jobs}" if build_jobs > 0 else ""
        inner = (
            "cmake -S /tiering -B /build -G Ninja -DCMAKE_BUILD_TYPE=Release "
            "-DCMAKE_C_COMPILER=gcc-13 -DCMAKE_CXX_COMPILER=g++-13 "
            "-DRADOS_INCLUDE_DIR=/ceph/src/src/include "
            "-DRADOS_LIBRARY=/ceph/build/lib/librados.so.2 && "
            f"cmake --build /build {jobs_flag} --target rgw-tiering-agent rgw-tiering-ingress"
        )
        _run(
            [
                "docker",
                "run",
                "--rm",
                "--init",
                "-u",
                f"{uid}:{gid}",
                *_cpuset_args(cpuset_cpus),
                "-v",
                f"{src_abs}:/tiering:ro",
                "-v",
                f"{cpp_build}:/build",
                "-v",
                f"{ceph_build_abs}:/ceph/build:ro",
                "-v",
                f"{ceph_src_abs}:/ceph/src:ro",
                build_image,
                "bash",
                "-euo",
                "pipefail",
                "-c",
                inner,
            ]
        )
    else:
        env = dict(os.environ)
        env["CMAKE_PREFIX_PATH"] = str(ceph_build_abs)
        _run(
            [
                "cmake",
                "-S",
                str(src_abs),
                "-B",
                str(cpp_build),
                "-G",
                "Ninja",
                "-DCMAKE_BUILD_TYPE=Release",
                f"-DRADOS_INCLUDE_DIR={ceph_src_abs / 'src' / 'include'}",
                f"-DRADOS_LIBRARY={ceph_build_abs / 'lib' / 'librados.so.2'}",
            ],
            env=env,
        )
        _run(
            [
                "cmake",
                "--build",
                str(cpp_build),
                *jobs_arg,
                "--target",
                "rgw-tiering-agent",
                "rgw-tiering-ingress",
            ]
        )


def build_images(
    *,
    src_dir: Path,
    revision: str,
    out_dir: Path,
    ceph_build: Path = Path(DEFAULT_CEPH_BUILD),
    ceph_source: Path = Path(DEFAULT_CEPH_SOURCE),
    build_image: str = "",
    sender_image: str = DEFAULT_CEPH_IMAGE,
    prebuilt_transitiond: bool = False,
    cpuset_cpus: str = "",
    build_jobs: int = 0,
    skip_sender: bool = False,
    tag: str = "",
    baseline: str = "",
    component_diff_empty: bool = True,
    bench_uncommitted: bool = False,
    rgw_socket_path: str = DEFAULT_RGW_SOCKET_PATH,
    rgw_module_path: str = DEFAULT_RGW_MODULE_PATH,
) -> None:
    """Build C++ binaries, Docker images, optional sender module, SHA256SUMS, and provenance."""
    if not _REV_RE.match(revision):
        raise ValueError(f"--revision must be a 40-character hex string: {revision!r}")
    validate_lua_path("--rgw-module-path", rgw_module_path)
    validate_lua_path("--rgw-socket-path", rgw_socket_path)
    _check_empty_out_dir(out_dir)

    resolved_tag = tag or revision[:7]
    src_abs = src_dir.resolve()
    out_abs = out_dir.resolve()
    ceph_build_abs = ceph_build.resolve()
    ceph_src_abs = ceph_source.resolve()

    ctx_dir = out_abs / "ctx"
    images_dir = out_abs / "images"
    sender_dir = out_abs / "sender"
    logs_dir = out_abs / "logs"
    cpp_build = out_abs / "cpp-build"
    for d in (ctx_dir, images_dir, logs_dir):
        d.mkdir(parents=True, exist_ok=True)

    # 1. Build rgw-tiering-agent and rgw-tiering-ingress via CMake/Ninja.
    _build_agent_and_ingress(
        src_abs=src_abs,
        cpp_build=cpp_build,
        ceph_build_abs=ceph_build_abs,
        ceph_src_abs=ceph_src_abs,
        build_image=build_image,
        cpuset_cpus=cpuset_cpus,
        build_jobs=build_jobs,
    )

    # 2. Obtain or build rgw-tier-transitiond and reject test-hooks builds.
    if prebuilt_transitiond:
        trans_bin = _find_transitiond(ceph_build_abs)
        (logs_dir / "ninja-transitiond.log").write_text(
            f"reused prebuilt {trans_bin}\n", encoding="utf-8"
        )
    else:
        _verify_ceph_build_transitiond_source(ceph_build_abs, src_abs)
        ninja_cmd = ["ninja", "-C", str(ceph_build_abs)]
        if build_jobs > 0:
            ninja_cmd.extend(["-j", str(build_jobs)])
        ninja_cmd.append("rgw-tier-transitiond")
        ninja_res = _run(ninja_cmd, capture=True)
        (logs_dir / "ninja-transitiond.log").write_text(ninja_res.stdout, encoding="utf-8")
        trans_bin = _find_transitiond(ceph_build_abs)

    if TEST_HOOKS_MARKER in trans_bin.read_bytes():
        raise RuntimeError("refusing to package transitiond built with test hooks")

    # 3. Stage contexts and strip copies.
    librados_real = (ceph_build_abs / "lib" / "librados.so.2").resolve()
    libcommon_real = (ceph_build_abs / "lib" / "libceph-common.so.2").resolve()

    comp_specs = (
        ("agent", cpp_build / "agent" / "rgw-tiering-agent", "rgw-tiering-agent"),
        ("ingress", cpp_build / "ingress" / "rgw-tiering-ingress", "rgw-tiering-ingress"),
        ("transitiond", trans_bin, "rgw-tier-transitiond"),
    )
    artifacts: dict[str, dict[str, int | str]] = {}
    for comp, bin_src, bin_name in comp_specs:
        cctx = ctx_dir / comp
        art = cctx / "artifact"
        art.mkdir(parents=True, exist_ok=True)
        shutil.copy2(src_abs / "bench" / "container" / comp / "Dockerfile", cctx / "Dockerfile")
        bin_dst = art / bin_name
        shutil.copy2(bin_src, bin_dst)
        bin_dst.chmod(0o755)
        shutil.copy2(librados_real, art / "librados.so.2")
        shutil.copy2(libcommon_real, art / "libceph-common.so.2")
        artifacts[bin_name] = _strip_and_record(
            bin_dst, build_image=build_image, cpuset_cpus=cpuset_cpus
        )
        lib_r = _strip_and_record(
            art / "librados.so.2", build_image=build_image, cpuset_cpus=cpuset_cpus
        )
        lib_c = _strip_and_record(
            art / "libceph-common.so.2", build_image=build_image, cpuset_cpus=cpuset_cpus
        )
        if comp == "agent":
            artifacts["librados.so.2"] = lib_r
            artifacts["libceph-common.so.2"] = lib_c

    # 4. Build images, check ldd, save tar.gz archives.
    ldd_targets = {
        "agent": "/opt/rgw-tiering/bin/rgw-tiering-agent",
        "ingress": "/opt/rgw-tiering/bin/rgw-tiering-ingress",
        "transitiond": "/opt/rgw-tier-transitiond/bin/rgw-tier-transitiond",
    }
    images: dict[str, dict[str, int | str]] = {}
    for comp, _, _ in comp_specs:
        image = f"rgw-tiering-{comp}:{resolved_tag}"
        _run(
            [
                "docker",
                "build",
                *_cpuset_args(cpuset_cpus),
                "--build-arg",
                f"REVISION={revision}",
                "--label",
                f"org.opencontainers.image.revision={revision}",
                "-t",
                image,
                str(ctx_dir / comp),
            ]
        )
        ldd_out = _run(
            [
                "docker",
                "run",
                "--rm",
                *_cpuset_args(cpuset_cpus),
                "--entrypoint",
                "ldd",
                image,
                ldd_targets[comp],
            ],
            capture=True,
        ).stdout
        (images_dir / f"{comp}.ldd.txt").write_text(ldd_out, encoding="utf-8")
        if "not found" in ldd_out.lower():
            raise RuntimeError(f"missing shared library detected in {comp}.ldd.txt")

        tar_path = images_dir / f"rgw-tiering-{comp}-{resolved_tag}.tar.gz"
        img_id, img_size, tar_sha, tar_size = _save_image_gzip(image, tar_path)
        images[comp] = {
            "image_id": img_id,
            "image_size": img_size,
            "tar_sha256": tar_sha,
            "tar_size": tar_size,
        }

    # 5. Optional sender build.
    sender_info: dict[str, Any] | None = None
    if not skip_sender:
        build_sender(
            src_dir=src_abs,
            out_dir=sender_dir,
            rgw_module_path=rgw_module_path,
            rgw_socket_path=rgw_socket_path,
            ceph_image=sender_image,
            cpuset_cpus=cpuset_cpus,
        )
        strip_data = _validate_strip_json(sender_dir / "strip.json")
        s_size, s_sha = _file_stats(sender_dir / "rgw_tiering_sender.so")
        sender_info = {"sha256": s_sha, "size": s_size, "strip": strip_data}

    # 6. Checksums and atomic provenance.json.
    _write_sha256sums(out_abs, include_sender=not skip_sender)
    docker_ver = _run(["docker", "--version"], capture=True).stdout.strip()
    provenance = _build_provenance(
        revision=revision,
        tag=resolved_tag,
        baseline=baseline,
        component_diff_empty=component_diff_empty,
        bench_uncommitted=bench_uncommitted,
        python_version=sys.version.split()[0],
        docker_version=docker_ver,
        ceph_build_path=str(ceph_build_abs),
        build_image=build_image,
        sender_image=sender_image,
        skip_sender=skip_sender,
        artifacts=artifacts,
        images=images,
        sender_info=sender_info,
    )
    _atomic_write_json(out_abs / "provenance.json", provenance)


def is_allowed_remote_root(canonical_root: str) -> bool:
    """Allow only /scratch/bench-images, /scratch/bench, or /scratch/bench-lifecycle."""
    for prefix in _ALLOWED_REMOTE_ROOTS:
        if canonical_root == prefix or canonical_root.startswith(prefix + "/"):
            return True
    return False


def build_remote(
    *,
    repo_root: Path,
    remote_host: str,
    baseline: str,
    remote_root: str = DEFAULT_REMOTE_ROOT,
    tag: str = "",
    build_image: str = "",
    cpuset_cpus: str = "",
    build_jobs: int = 0,
    prebuilt_transitiond: bool = False,
    rgw_module_path: str = "",
    rgw_socket_path: str = "",
) -> None:
    """Sync component trees to remote_host and run container image builds there."""
    if not remote_host.strip():
        raise ValueError("--host is required")
    if not remote_root.startswith("/"):
        raise ValueError(f"--remote-root must be an absolute path: {remote_root!r}")
    if not baseline:
        raise ValueError("--baseline is required")

    canon_cmd = f"realpath -m {shlex.quote(remote_root)}"
    canonical = _run(["ssh", remote_host, canon_cmd], capture=True).stdout.strip()
    if not is_allowed_remote_root(canonical):
        raise RuntimeError(
            "canonical remote root must be under /scratch/bench-images, /scratch/bench, "
            f"or /scratch/bench-lifecycle, got: {canonical!r}"
        )

    status_out = _run(
        ["git", "-C", str(repo_root), "status", "--porcelain", "--", *_COMPONENT_DIRS],
        capture=True,
    ).stdout
    if status_out.strip():
        raise RuntimeError(f"uncommitted changes in components:\n{status_out}")

    revision = _run(["git", "-C", str(repo_root), "rev-parse", "HEAD"], capture=True).stdout.strip()
    diff_out = _run(
        [
            "git",
            "-C",
            str(repo_root),
            "diff",
            "--stat",
            baseline,
            revision,
            "--",
            *_COMPONENT_DIRS,
        ],
        capture=True,
    ).stdout
    if diff_out.strip():
        raise RuntimeError(f"component diff against baseline {baseline} is not empty:\n{diff_out}")

    bench_status = _run(
        ["git", "-C", str(repo_root), "status", "--porcelain", "--", "bench"],
        capture=True,
    ).stdout
    bench_uncommitted = bool(bench_status.strip())
    resolved_tag = tag or revision[:7]
    remote_src = f"{canonical}/src/{resolved_tag}"
    remote_out = f"{canonical}/out/{resolved_tag}"

    check_out = (
        f"if [ -d {shlex.quote(remote_out)} ] && "
        f'[ -n "$(ls -A {shlex.quote(remote_out)} 2>/dev/null)" ]; then echo nonempty; fi'
    )
    if _run(["ssh", remote_host, check_out], capture=True).stdout.strip() == "nonempty":
        raise RuntimeError(f"remote output directory exists and is not empty: {remote_out}")

    _run(["ssh", remote_host, f"mkdir -p {shlex.quote(remote_src)}"])
    rsync_sources = [str(repo_root / d) for d in (*_COMPONENT_DIRS, "bench", "cmake")]
    rsync_sources += [str(repo_root / "CMakeLists.txt"), str(repo_root / "CMakePresets.json")]
    _run(
        [
            "rsync",
            "-a",
            "--delete",
            "--exclude",
            ".git",
            "--exclude",
            "build*/",
            "--exclude",
            "__pycache__",
            *rsync_sources,
            f"{remote_host}:{remote_src}/",
        ]
    )

    remote_argv = [
        "bash",
        f"{remote_src}/bench/container/build-images.sh",
        "--src",
        remote_src,
        "--revision",
        revision,
        "--tag",
        resolved_tag,
        "--baseline",
        baseline,
        "--component-diff-empty",
        "--bench-uncommitted",
        "true" if bench_uncommitted else "false",
        "--out",
        remote_out,
    ]
    if build_image:
        remote_argv.extend(["--build-image", build_image])
    if cpuset_cpus:
        remote_argv.extend(["--cpuset-cpus", cpuset_cpus])
    if build_jobs > 0:
        remote_argv.extend(["--build-jobs", str(build_jobs)])
    if prebuilt_transitiond:
        remote_argv.append("--prebuilt-transitiond")
    if rgw_module_path:
        remote_argv.extend(["--rgw-module-path", rgw_module_path])
    if rgw_socket_path:
        remote_argv.extend(["--rgw-socket-path", rgw_socket_path])
    _run(["ssh", remote_host, " ".join(shlex.quote(a) for a in remote_argv)])


def _parse_bool(text: str) -> bool:
    low = text.lower()
    if low == "true":
        return True
    if low == "false":
        return False
    raise argparse.ArgumentTypeError(f"expected true or false, got {text!r}")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(prog="rgw_tiering_bench.container_build")
    sub = parser.add_subparsers(dest="mode", required=True)

    p_img = sub.add_parser("images")
    p_img.add_argument("--src", required=True)
    p_img.add_argument("--revision", required=True)
    p_img.add_argument("--out", required=True)
    p_img.add_argument("--ceph-build", default=DEFAULT_CEPH_BUILD)
    p_img.add_argument("--ceph-source", default=DEFAULT_CEPH_SOURCE)
    p_img.add_argument("--build-image", default="")
    p_img.add_argument("--sender-image", default=DEFAULT_CEPH_IMAGE)
    p_img.add_argument("--prebuilt-transitiond", action="store_true")
    p_img.add_argument("--cpuset-cpus", default="")
    p_img.add_argument("--build-jobs", type=int, default=0)
    p_img.add_argument("--skip-sender", action="store_true")
    p_img.add_argument("--tag", default="")
    p_img.add_argument("--baseline", default="")
    p_img.add_argument("--component-diff-empty", action="store_true")
    p_img.add_argument("--bench-uncommitted", type=_parse_bool, default=False)
    p_img.add_argument("--rgw-socket-path", default=DEFAULT_RGW_SOCKET_PATH)
    p_img.add_argument("--rgw-module-path", default=DEFAULT_RGW_MODULE_PATH)

    p_snd = sub.add_parser("sender")
    p_snd.add_argument("--src", required=True)
    p_snd.add_argument("--out", required=True)
    p_snd.add_argument("--rgw-module-path", default="")
    p_snd.add_argument("--rgw-socket-path", default="")
    p_snd.add_argument("--ceph-image", default=DEFAULT_CEPH_IMAGE)
    p_snd.add_argument("--cpuset-cpus", default="")

    p_rem = sub.add_parser("remote")
    p_rem.add_argument("--host", required=True)
    p_rem.add_argument("--baseline", required=True)
    p_rem.add_argument("--remote-root", default=DEFAULT_REMOTE_ROOT)
    p_rem.add_argument("--tag", default="")
    p_rem.add_argument("--build-image", default="")
    p_rem.add_argument("--cpuset-cpus", default="")
    p_rem.add_argument("--build-jobs", type=int, default=0)
    p_rem.add_argument("--prebuilt-transitiond", action="store_true")
    p_rem.add_argument("--rgw-module-path", default="")
    p_rem.add_argument("--rgw-socket-path", default="")

    try:
        ns = parser.parse_args(argv)
    except SystemExit as exc:
        return int(exc.code) if isinstance(exc.code, int) else 2

    try:
        if ns.mode == "images":
            build_images(
                src_dir=Path(ns.src),
                revision=ns.revision,
                out_dir=Path(ns.out),
                ceph_build=Path(ns.ceph_build),
                ceph_source=Path(ns.ceph_source),
                build_image=ns.build_image,
                sender_image=ns.sender_image,
                prebuilt_transitiond=ns.prebuilt_transitiond,
                cpuset_cpus=ns.cpuset_cpus,
                build_jobs=ns.build_jobs,
                skip_sender=ns.skip_sender,
                tag=ns.tag,
                baseline=ns.baseline,
                component_diff_empty=ns.component_diff_empty,
                bench_uncommitted=ns.bench_uncommitted,
                rgw_socket_path=ns.rgw_socket_path,
                rgw_module_path=ns.rgw_module_path,
            )
        elif ns.mode == "sender":
            build_sender(
                src_dir=Path(ns.src),
                out_dir=Path(ns.out),
                rgw_module_path=ns.rgw_module_path,
                rgw_socket_path=ns.rgw_socket_path,
                ceph_image=ns.ceph_image,
                cpuset_cpus=ns.cpuset_cpus,
            )
        else:
            repo_root = Path(__file__).resolve().parents[2]
            build_remote(
                repo_root=repo_root,
                remote_host=ns.host,
                baseline=ns.baseline,
                remote_root=ns.remote_root,
                tag=ns.tag,
                build_image=ns.build_image,
                cpuset_cpus=ns.cpuset_cpus,
                build_jobs=ns.build_jobs,
                prebuilt_transitiond=ns.prebuilt_transitiond,
                rgw_module_path=ns.rgw_module_path,
                rgw_socket_path=ns.rgw_socket_path,
            )
    except ValueError as exc:
        sys.stderr.write(f"error: {exc}\n")
        return 2
    except (OSError, RuntimeError, subprocess.CalledProcessError) as exc:
        sys.stderr.write(f"error: {exc}\n")
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
