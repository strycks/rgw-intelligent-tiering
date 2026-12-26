# SPDX-License-Identifier: LGPL-2.1-or-later
"""Fixtures shared by the cluster tests."""

from collections.abc import Callable, Iterator
import os
from pathlib import Path
from typing import Any
import uuid

import boto3
from botocore.config import Config
import pytest

from cluster import ClusterEnv, delete_bucket_completely
from daemon import DaemonHandle


@pytest.fixture(scope="session")
def cluster() -> ClusterEnv:
    """Return the local vstart cluster helper, or skip when no cluster is available."""
    env = ClusterEnv.discover()
    reason = env.cluster_skip_reason()
    if reason is not None:
        pytest.skip(reason)
    env.ensure_cold_storage_class()
    return env


@pytest.fixture(scope="session")
def daemon_bin(cluster: ClusterEnv) -> Path:
    if not cluster.daemon_bin.is_file() or not os.access(cluster.daemon_bin, os.X_OK):
        raise RuntimeError(
            f"cluster {cluster.s3_endpoint} is reachable, but transition daemon binary is "
            f"missing or not executable at {cluster.daemon_bin}"
        )
    return cluster.daemon_bin


@pytest.fixture(scope="session")
def testhooks_bin(cluster: ClusterEnv) -> Path:
    if not cluster.testhooks_bin.is_file() or not os.access(cluster.testhooks_bin, os.X_OK):
        raise RuntimeError(
            f"cluster {cluster.s3_endpoint} is reachable, but testhooks daemon binary is "
            f"missing or not executable at {cluster.testhooks_bin}"
        )
    return cluster.testhooks_bin


@pytest.fixture(scope="session")
def pending_tool_bin(cluster: ClusterEnv) -> Path:
    if not cluster.pending_tool_bin.is_file() or not os.access(cluster.pending_tool_bin, os.X_OK):
        raise RuntimeError(
            f"cluster {cluster.s3_endpoint} is reachable, but pending index tool binary is "
            f"missing or not executable at {cluster.pending_tool_bin}"
        )
    return cluster.pending_tool_bin


@pytest.fixture(scope="session")
def s3() -> Any:
    """S3 client for the test user that vstart creates in every cluster."""
    # Fixed, public values from Ceph's vstart.sh; they open nothing but throwaway clusters.
    access_key = "0555b35654ad1656d804"
    secret_key = "h7GhxuBLTrlhVUyxSPUKUV8r/2EI4ngqJxD7iBdBYLhwluN30JaT3Q=="  # gitleaks:allow
    return boto3.client(
        "s3",
        endpoint_url=os.environ.get("S3_ENDPOINT", "http://127.0.0.1:8000"),
        aws_access_key_id=access_key,
        aws_secret_access_key=secret_key,
        region_name="us-east-1",
        config=Config(s3={"addressing_style": "path"}, retries={"max_attempts": 1}),
    )


@pytest.fixture
def bucket_factory(
    cluster: ClusterEnv, s3: Any
) -> Iterator[Callable[[str], tuple[str, str]]]:
    """Create isolated plain, versioned, or suspended buckets and clean them up afterwards."""
    created: list[str] = []

    def create(versioning: str = "none") -> tuple[str, str]:
        name = f"it-{uuid.uuid4().hex[:14]}"
        s3.create_bucket(Bucket=name)
        created.append(name)
        if versioning == "enabled":
            s3.put_bucket_versioning(
                Bucket=name, VersioningConfiguration={"Status": "Enabled"}
            )
        elif versioning == "suspended":
            s3.put_bucket_versioning(
                Bucket=name, VersioningConfiguration={"Status": "Suspended"}
            )
        elif versioning != "none":
            raise ValueError(f"unsupported versioning mode: {versioning}")
        bucket_id = cluster.bucket_stats(name)["id"]
        return name, bucket_id

    try:
        yield create
    finally:
        failures: list[str] = []
        for name in created:
            try:
                delete_bucket_completely(s3, name)
            except Exception as exc:
                failures.append(str(exc))
        if failures:
            raise RuntimeError("bucket cleanup failed: " + " | ".join(failures))


@pytest.fixture
def daemon_factory(cluster: ClusterEnv) -> Iterator[Callable[..., DaemonHandle]]:
    """Start transition daemon instances with generated configs and stop them on teardown."""
    handles: list[DaemonHandle] = []

    def start(
        *,
        binary: Path | None = None,
        pause_hooks: bool = False,
        copy_delay_sec: float | None = None,
        stdout_fifo: bool = False,
        extra_env: dict[str, str] | None = None,
        run_dir: Path | None = None,
        auto_start: bool = True,
        **config_overrides: Any,
    ) -> DaemonHandle:
        target_bin = binary or (cluster.testhooks_bin if pause_hooks else cluster.daemon_bin)
        if not target_bin.is_file() or not os.access(target_bin, os.X_OK):
            raise RuntimeError(
                f"cluster {cluster.s3_endpoint} is reachable, but daemon binary is missing or "
                f"not executable at {target_bin}"
            )
        handle = DaemonHandle(
            binary=target_bin,
            ceph_conf=cluster.ceph_conf,
            keyring=cluster.keyring,
            run_dir=run_dir,
            pause_hooks=pause_hooks,
            copy_delay_sec=copy_delay_sec,
            stdout_fifo=stdout_fifo,
            extra_env=extra_env,
            config_overrides=config_overrides,
        )
        handles.append(handle)
        if auto_start:
            handle.start()
        return handle

    try:
        yield start
    finally:
        for handle in reversed(handles):
            handle.cleanup()
