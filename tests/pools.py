# SPDX-License-Identifier: LGPL-2.1-or-later
"""Dedicated RADOS pools and byte-preserving OMAP reads for cluster tests."""

import os
import shutil
import subprocess
import uuid
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass
from pathlib import Path

import pytest

BOOTSTRAP_NUM_SHARDS = 65536


def djb32(data: bytes) -> int:
    h = 5381
    for b in data:
        h = (h * 33 + b) & 0xFFFFFFFF
    return h


def find_ceph_tools(conf: Path) -> tuple[Path, Path]:
    ceph_build = Path(os.environ.get("CEPH_BUILD", str(conf.parent)))
    bin_dir = ceph_build / "bin"
    ceph_bin = bin_dir / "ceph"
    rados_bin = bin_dir / "rados"
    if ceph_bin.is_file() and rados_bin.is_file():
        return ceph_bin, rados_bin
    sys_ceph = shutil.which("ceph")
    sys_rados = shutil.which("rados")
    if sys_ceph and sys_rados:
        return Path(sys_ceph), Path(sys_rados)
    raise RuntimeError(f"ceph/rados binaries not found near {bin_dir} or on PATH")


@dataclass
class RadosPools:
    conf: Path
    ceph_bin: Path
    rados_bin: Path
    lib_dir: Path
    state_pool: str
    control_pool: str
    counter_pool: str
    schedule_pool: str
    base_namespace: str
    day_seconds: int = 86400

    @property
    def namespace(self) -> str:
        return f"{self.base_namespace}-d{self.day_seconds}"

    def _env(self) -> dict[str, str]:
        env = dict(os.environ)
        if self.lib_dir.is_dir():
            existing = env.get("LD_LIBRARY_PATH", "")
            env["LD_LIBRARY_PATH"] = f"{self.lib_dir}:{existing}" if existing else str(self.lib_dir)
        return env

    def ceph(self, *args: str, check: bool = True) -> subprocess.CompletedProcess[str]:
        cmd = [str(self.ceph_bin), "-c", str(self.conf), *args]
        return subprocess.run(cmd, env=self._env(), text=True, capture_output=True, check=check)

    def rados(self, *args: str, check: bool = True) -> subprocess.CompletedProcess[str]:
        cmd = [str(self.rados_bin), "-c", str(self.conf), *args]
        return subprocess.run(cmd, env=self._env(), text=True, capture_output=True, check=check)

    def list_objects(self, pool: str, namespace: str | None = None) -> list[str]:
        ns = self.namespace if namespace is None else namespace
        args = ["-p", pool]
        if ns:
            args.extend(["-N", ns])
        args.append("ls")
        res = self.rados(*args)
        return [line for line in res.stdout.splitlines() if line]

    def get_omap_bytes(
        self, pool: str, oid: str, namespace: str | None = None
    ) -> dict[bytes, bytes]:
        ns = self.namespace if namespace is None else namespace
        args = [str(self.rados_bin), "-c", str(self.conf), "-p", pool]
        if ns:
            args.extend(["-N", ns])
        args.extend(["listomapvals", oid])
        res = subprocess.run(args, env=self._env(), capture_output=True, check=False)
        if res.returncode != 0:
            if b"error getting omap keys" in res.stderr and b"(2) No such file" in res.stderr:
                return {}
            raise RuntimeError(f"cannot read {pool}/{oid}: {res.stderr!r}")
        lines = iter(res.stdout.splitlines())

        def hex_dump(header: bytes) -> bytes:
            # A dump line is the offset, the bytes, and the text between bars. The end offset and
            # an empty line follow the dump.
            size = int(header.split(b"(", 1)[1].split()[0])
            data = bytearray()
            for line in lines:
                if not line:
                    break
                data.extend(int(tok, 16) for tok in line.split(b"|", 1)[0].split()[1:])
            assert len(data) == size, (header, bytes(data))
            return bytes(data)

        out: dict[bytes, bytes] = {}
        for line in lines:
            # Keys with unprintable bytes are dumped like values.
            key = hex_dump(line) if line.startswith(b"key (") else line
            out[key] = hex_dump(next(lines))
        return out

    def get_omap(self, pool: str, oid: str, namespace: str | None = None) -> dict[str, str]:
        return {
            k.decode("utf-8", errors="replace"): v.decode("utf-8", errors="replace")
            for k, v in self.get_omap_bytes(pool, oid, namespace).items()
        }

    def set_omap(
        self, pool: str, oid: str, key: str, value: str, namespace: str | None = None
    ) -> None:
        ns = self.namespace if namespace is None else namespace
        args = ["-p", pool]
        if ns:
            args.extend(["-N", ns])
        args.extend(["setomapval", oid, key, value])
        self.rados(*args)

    def set_bucket_control(
        self,
        *,
        tenant: str,
        bucket_instance: str,
        bucket_name: str,
        shard_version: int = 0,
        num_shards: int = BOOTSTRAP_NUM_SHARDS,
        status: str = "ACTIVE",
        target_num_shards: int = BOOTSTRAP_NUM_SHARDS,
        deleted_day: int | None = None,
    ) -> None:
        oid = f"{tenant}.{bucket_instance}"
        self.set_omap(self.control_pool, oid, "bucket_name", bucket_name)
        self.set_omap(self.control_pool, oid, "shard_version", str(shard_version))
        self.set_omap(self.control_pool, oid, "num_shards", str(num_shards))
        self.set_omap(self.control_pool, oid, "reshard_status", status)
        self.set_omap(self.control_pool, oid, "target_num_shards", str(target_num_shards))
        if deleted_day is not None:
            self.set_omap(self.control_pool, oid, "deleted_day", str(deleted_day))


@pytest.fixture
def ingress_pools(request) -> RadosPools:
    conf_str = os.environ.get("TIERING_TEST_CONF") or os.environ.get("CEPH_CONF")
    conf = (
        Path(conf_str) if conf_str else Path(os.getenv("CEPH_BUILD", "/ceph/build")) / "ceph.conf"
    )
    if not conf.is_file():
        raise RuntimeError(f"Ceph conf not found at {conf}")

    ceph_bin, rados_bin = find_ceph_tools(conf)
    lib_dir = conf.parent / "lib"
    tag = uuid.uuid4().hex[:10]
    pools = RadosPools(
        conf=conf,
        ceph_bin=ceph_bin,
        rados_bin=rados_bin,
        lib_dir=lib_dir,
        state_pool=f"it-in-{tag}-state",
        control_pool=f"it-in-{tag}-control",
        counter_pool=f"it-in-{tag}-cnt",
        schedule_pool=f"it-in-{tag}-sched",
        base_namespace=f"in-{tag}",
    )
    created = []

    def create(pool):
        pools.ceph("osd", "pool", "create", pool, "4", "4")
        created.append(pool)
        pools.ceph("osd", "pool", "application", "enable", pool, "rados")

    def delete(pool):
        pools.ceph("osd", "pool", "delete", pool, pool, "--yes-i-really-really-mean-it")

    names = (pools.state_pool, pools.control_pool, pools.counter_pool, pools.schedule_pool)

    def cleanup():
        errors = []
        with ThreadPoolExecutor(max_workers=len(names)) as executor:
            pending = {pool: executor.submit(delete, pool) for pool in created}
            for pool, future in pending.items():
                if error := future.exception():
                    error.add_note(f"deleting pool {pool}: {getattr(error, 'stderr', '')}")
                    errors.append(error)
        if errors:
            raise BaseExceptionGroup("pool cleanup", errors)

    # A finalizer runs even after partial setup. Pytest reports its failures
    # separately from the original setup or test failure.
    request.addfinalizer(cleanup)
    with ThreadPoolExecutor(max_workers=len(names)) as executor:
        list(executor.map(create, names))
    return pools
