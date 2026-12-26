# SPDX-License-Identifier: LGPL-2.1-or-later
"""Functional integration tests for transition daemon operations and lifecycle."""

from concurrent.futures import ThreadPoolExecutor
import os
import signal
import subprocess
import time

from cluster import (
    COLD_CLASS,
    assert_s3_absent,
    assert_s3_object,
    latest_version_state,
    md5_bytes,
    parse_ceph_mtime_ns,
)
from daemon import wait_until
from transition_client import TransitionClient


def _upload_object(s3, bucket: str, key: str, body: bytes) -> tuple[str, str]:
    resp = s3.put_object(Bucket=bucket, Key=key, Body=body)
    return resp.get("VersionId", ""), md5_bytes(body)


def test_discover_reports_standard_object_without_mutating_it(s3, bucket_factory, daemon_factory):
    daemon = daemon_factory()
    bucket, bucket_id = bucket_factory("none")
    key = "plain-object"
    _, expected_md5 = _upload_object(s3, bucket, key, b"discover-payload")

    reply = daemon.client.discover(bucket=bucket, bucket_id=bucket_id, key=key)

    assert reply.outcome == "DISCOVERED"
    assert reply.error_code == 0
    assert reply.present
    assert reply.id_tag_real
    assert reply.is_current
    assert reply.storage_class == "STANDARD"
    assert_s3_object(s3, bucket, key, storage_class="STANDARD", md5_hex=expected_md5)


def test_transition_moves_unversioned_object_to_cold_preserving_data(
    s3, bucket_factory, daemon_factory
):
    daemon = daemon_factory()
    bucket, bucket_id = bucket_factory("none")
    key = "move-to-cold"
    _, expected_md5 = _upload_object(s3, bucket, key, b"transition-payload")

    before = daemon.client.discover(bucket=bucket, bucket_id=bucket_id, key=key)
    reply = daemon.client.transition(
        bucket=bucket, bucket_id=bucket_id, key=key, target_class=COLD_CLASS
    )

    assert reply.outcome == "COMPLETED"
    assert reply.error_code == 0
    assert reply.present
    assert reply.id_tag_real
    assert reply.is_current
    assert reply.storage_class == COLD_CLASS
    assert reply.mtime_ns == before.mtime_ns
    assert daemon.transition_event(reply.job_id)["decision"] == "rc_ok"
    assert_s3_object(s3, bucket, key, storage_class=COLD_CLASS, md5_hex=expected_md5)


def test_transition_to_current_storage_class_is_noop(
    cluster, s3, bucket_factory, daemon_factory
):
    daemon = daemon_factory()
    bucket, bucket_id = bucket_factory("none")
    key = "already-cold"
    _, expected_md5 = _upload_object(s3, bucket, key, b"noop-payload")

    first = daemon.client.transition(
        bucket=bucket, bucket_id=bucket_id, key=key, target_class=COLD_CLASS
    )
    assert first.outcome == "COMPLETED"

    marker = cluster.bucket_stats(bucket)["marker"]
    cold_before = cluster.cold_pool_objects_for_marker(marker)

    second = daemon.client.transition(
        bucket=bucket, bucket_id=bucket_id, key=key, target_class=COLD_CLASS
    )

    cold_after = cluster.cold_pool_objects_for_marker(marker)
    assert cold_after == cold_before
    assert second.outcome == "ALREADY_IN_TARGET"
    assert second.error_code == 0
    assert second.present
    assert second.id_tag_real
    assert second.is_current
    assert second.storage_class == COLD_CLASS
    assert daemon.transition_event(second.job_id)["decision"] == "pre_already_in_target"
    assert_s3_object(s3, bucket, key, storage_class=COLD_CLASS, md5_hex=expected_md5)


def test_transition_rejects_stale_expected_mtime_after_overwrite(
    s3, bucket_factory, daemon_factory
):
    daemon = daemon_factory()
    bucket, bucket_id = bucket_factory("none")
    key = "stale-mtime"
    _upload_object(s3, bucket, key, b"first-generation")

    before = daemon.client.discover(bucket=bucket, bucket_id=bucket_id, key=key)
    _, second_md5 = _upload_object(s3, bucket, key, b"second-generation")

    reply = daemon.client.transition(
        bucket=bucket,
        bucket_id=bucket_id,
        key=key,
        target_class=COLD_CLASS,
        expected_mtime_ns=before.mtime_ns,
    )

    assert reply.outcome == "STALE"
    assert reply.error_code == -125
    assert daemon.transition_event(reply.job_id)["decision"] == "pre_expected_mtime_mismatch"
    assert_s3_object(s3, bucket, key, storage_class="STANDARD", md5_hex=second_md5)


def test_transition_moves_cold_object_back_to_standard(s3, bucket_factory, daemon_factory):
    daemon = daemon_factory()
    bucket, bucket_id = bucket_factory("none")
    key = "move-back-to-standard"
    _, expected_md5 = _upload_object(s3, bucket, key, b"roundtrip-payload")

    to_cold = daemon.client.transition(
        bucket=bucket, bucket_id=bucket_id, key=key, target_class=COLD_CLASS
    )
    assert to_cold.outcome == "COMPLETED"

    to_std = daemon.client.transition(
        bucket=bucket, bucket_id=bucket_id, key=key, target_class="STANDARD"
    )

    assert to_std.outcome == "COMPLETED"
    assert to_std.error_code == 0
    assert daemon.transition_event(to_std.job_id)["decision"] == "rc_ok"
    assert_s3_object(s3, bucket, key, storage_class="STANDARD", md5_hex=expected_md5)


def test_transition_moves_noncurrent_version_leaving_latest_untouched(
    s3, bucket_factory, daemon_factory
):
    daemon = daemon_factory()
    bucket, bucket_id = bucket_factory("enabled")
    key = "versioned-object"
    v1, md5_v1 = _upload_object(s3, bucket, key, b"version-one")
    v2, md5_v2 = _upload_object(s3, bucket, key, b"version-two")

    reply = daemon.client.transition(
        bucket=bucket,
        bucket_id=bucket_id,
        key=key,
        version_id=v1,
        target_class=COLD_CLASS,
    )

    assert reply.outcome == "COMPLETED"
    assert reply.error_code == 0
    assert daemon.transition_event(reply.job_id)["decision"] == "rc_ok"
    assert_s3_object(s3, bucket, key, version_id=v1, storage_class=COLD_CLASS, md5_hex=md5_v1)
    assert_s3_object(s3, bucket, key, version_id=v2, storage_class="STANDARD", md5_hex=md5_v2)
    assert latest_version_state(s3, bucket, key) == v2


def test_transition_moves_current_null_version_in_suspended_bucket(
    s3, bucket_factory, daemon_factory
):
    daemon = daemon_factory()
    bucket, bucket_id = bucket_factory("suspended")
    key = "suspended-null"
    _, expected_md5 = _upload_object(s3, bucket, key, b"null-version-body")

    reply = daemon.client.transition(
        bucket=bucket,
        bucket_id=bucket_id,
        key=key,
        version_id="null",
        target_class=COLD_CLASS,
    )

    assert reply.outcome == "COMPLETED"
    assert reply.error_code == 0
    assert daemon.transition_event(reply.job_id)["decision"] == "rc_ok"
    assert_s3_object(s3, bucket, key, version_id="null", storage_class=COLD_CLASS, md5_hex=expected_md5)
    assert latest_version_state(s3, bucket, key) == "null"


def test_transition_rejects_noncurrent_null_version_after_version_put(
    s3, bucket_factory, daemon_factory
):
    daemon = daemon_factory()
    bucket, bucket_id = bucket_factory("suspended")
    key = "noncurrent-null"
    _, null_md5 = _upload_object(s3, bucket, key, b"null-version-data")

    s3.put_bucket_versioning(Bucket=bucket, VersioningConfiguration={"Status": "Enabled"})
    v2, _ = _upload_object(s3, bucket, key, b"newer-version-data")

    reply = daemon.client.transition(
        bucket=bucket,
        bucket_id=bucket_id,
        key=key,
        version_id="null",
        target_class=COLD_CLASS,
    )

    assert reply.outcome == "UNSUPPORTED"
    assert reply.error_code == -95
    assert daemon.transition_event(reply.job_id)["decision"] == "pre_null_noncurrent"
    assert_s3_object(s3, bucket, key, version_id="null", storage_class="STANDARD", md5_hex=null_md5)
    assert latest_version_state(s3, bucket, key) == v2


def test_transition_returns_not_found_for_delete_marker_in_suspended_bucket(
    s3, bucket_factory, daemon_factory
):
    daemon = daemon_factory()
    bucket, bucket_id = bucket_factory("suspended")
    key = "deleted-suspended"
    _upload_object(s3, bucket, key, b"to-delete")
    s3.delete_object(Bucket=bucket, Key=key)

    reply = daemon.client.transition(
        bucket=bucket, bucket_id=bucket_id, key=key, target_class=COLD_CLASS
    )

    assert reply.outcome == "NOT_FOUND"
    assert daemon.transition_event(reply.job_id)["decision"] == "pre_entry_not_found"
    assert latest_version_state(s3, bucket, key) == "delete-marker"


def test_transition_rejects_null_version_hidden_by_delete_marker(
    s3, bucket_factory, daemon_factory
):
    daemon = daemon_factory()
    bucket, bucket_id = bucket_factory("none")
    key = "hidden-null"
    _, null_md5 = _upload_object(s3, bucket, key, b"null-under-marker")

    s3.put_bucket_versioning(Bucket=bucket, VersioningConfiguration={"Status": "Enabled"})
    s3.delete_object(Bucket=bucket, Key=key)

    disc = daemon.client.discover(bucket=bucket, bucket_id=bucket_id, key=key)
    assert disc.outcome == "DISCOVERED"
    assert not disc.is_current

    reply = daemon.client.transition(
        bucket=bucket,
        bucket_id=bucket_id,
        key=key,
        version_id="null",
        target_class=COLD_CLASS,
    )

    assert reply.outcome == "UNSUPPORTED"
    assert reply.error_code == -95
    assert daemon.transition_event(reply.job_id)["decision"] == "pre_null_noncurrent"
    assert_s3_object(s3, bucket, key, version_id="null", storage_class="STANDARD", md5_hex=null_md5)
    assert latest_version_state(s3, bucket, key) == "delete-marker"


def test_transition_returns_not_found_for_deleted_exact_version(
    s3, bucket_factory, daemon_factory
):
    daemon = daemon_factory()
    bucket, bucket_id = bucket_factory("enabled")
    key = "deleted-version"
    v1, _ = _upload_object(s3, bucket, key, b"gone-version")
    s3.delete_object(Bucket=bucket, Key=key, VersionId=v1)

    reply = daemon.client.transition(
        bucket=bucket,
        bucket_id=bucket_id,
        key=key,
        version_id=v1,
        target_class=COLD_CLASS,
    )

    assert reply.outcome == "NOT_FOUND"
    assert daemon.transition_event(reply.job_id)["decision"] == "pre_entry_not_found"
    assert_s3_absent(s3, bucket, key, version_id=v1)


def test_transition_returns_not_found_for_unknown_bucket_id(s3, bucket_factory, daemon_factory):
    daemon = daemon_factory()
    bucket, _ = bucket_factory("none")
    key = "unknown-bucket-obj"
    _upload_object(s3, bucket, key, b"bucket-missing")

    reply = daemon.client.transition(
        bucket=bucket,
        bucket_id="nonexistent-bucket-instance-id",
        key=key,
        target_class=COLD_CLASS,
    )

    assert reply.outcome == "NOT_FOUND"
    assert daemon.transition_event(reply.job_id)["decision"] == "pre_bucket_not_found"


def test_transition_rejects_disallowed_storage_class(s3, bucket_factory, daemon_factory):
    daemon = daemon_factory()
    bucket, bucket_id = bucket_factory("none")
    key = "disallowed-class"
    _, expected_md5 = _upload_object(s3, bucket, key, b"keep-standard")

    reply = daemon.client.transition(
        bucket=bucket,
        bucket_id=bucket_id,
        key=key,
        target_class="NONEXISTENT_TIER_CLASS",
    )

    assert reply.outcome == "INVALID_REQUEST"
    assert daemon.transition_event(reply.job_id)["decision"] == "pre_target_not_allowed"
    assert_s3_object(s3, bucket, key, storage_class="STANDARD", md5_hex=expected_md5)


def test_transition_rejects_disallowed_bucket_placement(s3, bucket_factory, daemon_factory):
    daemon = daemon_factory(allowed_placement_ids=["forbidden-placement"])
    bucket, bucket_id = bucket_factory("none")
    key = "disallowed-placement"
    _, expected_md5 = _upload_object(s3, bucket, key, b"keep-standard")

    reply = daemon.client.transition(
        bucket=bucket, bucket_id=bucket_id, key=key, target_class=COLD_CLASS
    )

    assert reply.outcome == "INVALID_REQUEST"
    assert daemon.transition_event(reply.job_id)["decision"] == "pre_placement_not_allowed"
    assert_s3_object(s3, bucket, key, storage_class="STANDARD", md5_hex=expected_md5)


def test_transition_keeps_zero_byte_object_readable(s3, bucket_factory, daemon_factory):
    daemon = daemon_factory()
    bucket, bucket_id = bucket_factory("none")
    key = "zero-byte-object"
    _, empty_md5 = _upload_object(s3, bucket, key, b"")

    reply = daemon.client.transition(
        bucket=bucket, bucket_id=bucket_id, key=key, target_class=COLD_CLASS
    )

    assert reply.outcome == "COMPLETED"
    assert reply.error_code == 0
    assert daemon.transition_event(reply.job_id)["decision"] == "rc_ok"
    assert_s3_object(s3, bucket, key, storage_class=COLD_CLASS, md5_hex=empty_md5)


def test_discover_finds_exact_keys_among_many_prefix_siblings(
    cluster, s3, bucket_factory, daemon_factory
):
    daemon = daemon_factory()
    bucket, bucket_id = bucket_factory("none")

    sibling_sizes = {"a": 101, "a0": 202, "a/b": 303, "aa": 404}
    for key, size in sibling_sizes.items():
        s3.put_object(Bucket=bucket, Key=key, Body=b"x" * size)

    def put_sibling(index: int) -> None:
        s3.put_object(Bucket=bucket, Key=f"a-{index:04d}", Body=b"y" * (1000 + index))

    with ThreadPoolExecutor(max_workers=16) as pool:
        list(pool.map(put_sibling, range(1500)))

    total = 0
    token = None
    while True:
        kwargs = {"Bucket": bucket, "MaxKeys": 1000}
        if token:
            kwargs["ContinuationToken"] = token
        page = s3.list_objects_v2(**kwargs)
        total += len(page.get("Contents", []))
        if not page.get("IsTruncated"):
            break
        token = page.get("NextContinuationToken")
    assert total == 1504

    for key, expected_size in (("a", 101), ("a-0001", 1001)):
        stat = cluster.object_stat(bucket, key)
        expected_mtime_ns = parse_ceph_mtime_ns(stat["mtime"])
        reply = daemon.client.discover(bucket=bucket, bucket_id=bucket_id, key=key)
        assert reply.outcome == "DISCOVERED"
        assert reply.present
        assert reply.size == expected_size
        # radosgw-admin formats mtime to microseconds while the daemon reports nanoseconds.
        assert reply.mtime_ns // 1_000 == expected_mtime_ns // 1_000

    missing = daemon.client.discover(bucket=bucket, bucket_id=bucket_id, key="a-9999x")
    assert missing.outcome == "NOT_FOUND"


def test_concurrent_transition_same_object_returns_busy(s3, bucket_factory, daemon_factory):
    daemon = daemon_factory(copy_delay_sec=1.0, worker_threads=2)
    bucket, bucket_id = bucket_factory("none")
    key = "busy-object"
    _, expected_md5 = _upload_object(s3, bucket, key, b"busy-payload")
    prev_delays = daemon.copy_delay_count()

    with ThreadPoolExecutor(max_workers=1) as pool:
        first_future = pool.submit(
            daemon.client.transition,
            bucket=bucket,
            bucket_id=bucket_id,
            key=key,
            target_class=COLD_CLASS,
        )
        delay_deadline = daemon.wait_copy_delay(after_count=prev_delays)
        second = daemon.client.transition(
            bucket=bucket, bucket_id=bucket_id, key=key, target_class=COLD_CLASS
        )
        daemon.assert_before_deadline(delay_deadline, "concurrent transition")
        first = first_future.result(timeout=30)

    assert first.outcome == "COMPLETED"
    assert daemon.transition_event(first.job_id)["decision"] == "rc_ok"
    assert second.outcome == "BUSY"
    assert daemon.transition_event(second.job_id)["decision"] == "pre_busy"
    assert_s3_object(s3, bucket, key, storage_class=COLD_CLASS, md5_hex=expected_md5)


def test_full_accept_queue_returns_overloaded_and_updates_metrics(
    s3, bucket_factory, daemon_factory
):
    daemon = daemon_factory(
        copy_delay_sec=2.0,
        worker_threads=1,
        accept_queue_capacity=1,
        metrics_interval_ms=1000,
    )
    bucket, bucket_id = bucket_factory("none")
    key = "overload-object"
    _, expected_md5 = _upload_object(s3, bucket, key, b"overload-payload")
    prev_delays = daemon.copy_delay_count()

    def timed_discover():
        reply = daemon.client.discover(
            bucket=bucket,
            bucket_id=bucket_id,
            key=key,
            timeout=15.0,
        )
        return reply, time.monotonic_ns()

    def timed_transition():
        reply = daemon.client.transition(
            bucket=bucket,
            bucket_id=bucket_id,
            key=key,
            target_class=COLD_CLASS,
            timeout=30.0,
        )
        return reply, time.monotonic_ns()

    with ThreadPoolExecutor(max_workers=6) as pool:
        main_future = pool.submit(timed_transition)
        delay_deadline = daemon.wait_copy_delay(after_count=prev_delays)
        delay_deadline_ns = time.monotonic_ns() + int(
            (delay_deadline - time.monotonic()) * 1_000_000_000
        )
        burst_futures = [pool.submit(timed_discover) for _ in range(5)]
        wait_until(
            lambda: any(ev.get("overloaded", 0) >= 1 for ev in daemon.metrics_events()),
            timeout=10.0,
            description="metrics overloaded counter increment",
        )
        daemon.assert_before_deadline(delay_deadline, "overload burst and metrics")
        burst_results = [future.result(timeout=20) for future in burst_futures]
        main_reply, main_recv_ns = main_future.result(timeout=30)

    overloaded = [
        (reply, recv_ns) for reply, recv_ns in burst_results if reply.outcome == "OVERLOADED"
    ]
    assert main_reply.outcome == "COMPLETED"
    assert daemon.transition_event(main_reply.job_id)["decision"] == "rc_ok"
    assert overloaded, "expected at least one OVERLOADED response"
    assert all(recv_ns < delay_deadline_ns for _reply, recv_ns in overloaded), (
        "expected OVERLOADED responses before injected copy delay elapsed"
    )
    assert all(recv_ns < main_recv_ns for _reply, recv_ns in overloaded), (
        "expected OVERLOADED responses before active transition completed"
    )
    assert any(ev.get("overloaded", 0) >= 1 for ev in daemon.metrics_events())
    assert_s3_object(s3, bucket, key, storage_class=COLD_CLASS, md5_hex=expected_md5)


def test_sigterm_drains_active_transition_and_exits_cleanly(
    s3, bucket_factory, daemon_factory
):
    daemon = daemon_factory(
        copy_delay_sec=1.5,
        worker_threads=1,
        accept_queue_capacity=4,
        shutdown_grace_ms=30000,
    )
    bucket, bucket_id = bucket_factory("none")
    key = "graceful-drain"
    _, expected_md5 = _upload_object(s3, bucket, key, b"drain-payload")
    prev_delays = daemon.copy_delay_count()

    with ThreadPoolExecutor(max_workers=2) as pool:
        active_future = pool.submit(
            daemon.client.transition,
            bucket=bucket,
            bucket_id=bucket_id,
            key=key,
            target_class=COLD_CLASS,
            timeout=30.0,
        )
        delay_deadline = daemon.wait_copy_delay(after_count=prev_delays)
        queued_future = pool.submit(
            daemon.client.discover,
            bucket=bucket,
            bucket_id=bucket_id,
            key=key,
            timeout=15.0,
        )
        wait_until(
            lambda: any(ev.get("queue_depth", 0) >= 1 for ev in daemon.metrics_events()),
            timeout=10.0,
            description="queued connection in metrics",
        )
        daemon.send_signal(signal.SIGTERM)
        daemon.wait_event("shutdown_begin", timeout=10.0)
        daemon.assert_before_deadline(delay_deadline, "SIGTERM during copy delay")
        queued_reply = queued_future.result(timeout=10)
        active_reply = active_future.result(timeout=30)

    exit_code = daemon.stop(timeout=15.0)
    assert exit_code == 0
    assert queued_reply.outcome == "SHUTTING_DOWN"
    assert active_reply.outcome == "COMPLETED"
    assert daemon.transition_event(active_reply.job_id)["decision"] == "rc_ok"
    assert any(ev.get("event") == "shutdown_clean" for ev in daemon.events())
    assert not daemon.socket_path.exists()
    assert_s3_object(s3, bucket, key, storage_class=COLD_CLASS, md5_hex=expected_md5)


def test_sigterm_forces_exit_after_grace_and_restart_completes_retry(
    s3, bucket_factory, daemon_factory
):
    daemon = daemon_factory(
        copy_delay_sec=2.5,
        worker_threads=1,
        shutdown_grace_ms=1000,
    )
    orig_config = daemon.config_path
    orig_socket = daemon.socket_path
    orig_lock = daemon.lock_path
    bucket, bucket_id = bucket_factory("none")
    key = "forced-shutdown"
    _, expected_md5 = _upload_object(s3, bucket, key, b"retry-after-restart")
    prev_delays = daemon.copy_delay_count()

    with ThreadPoolExecutor(max_workers=1) as pool:
        pool.submit(
            daemon.client.transition,
            bucket=bucket,
            bucket_id=bucket_id,
            key=key,
            target_class=COLD_CLASS,
            timeout=15.0,
        )
        delay_deadline = daemon.wait_copy_delay(after_count=prev_delays)
        daemon.send_signal(signal.SIGTERM)
        daemon.wait_event("shutdown_begin", timeout=10.0)
        daemon.assert_before_deadline(delay_deadline, "SIGTERM during copy delay")
        exit_code = daemon.stop(timeout=15.0, release_hooks=False)

    assert exit_code == 3
    assert any(ev.get("event") == "shutdown_forced" for ev in daemon.events())

    daemon.restart()
    assert daemon.config_path == orig_config
    assert daemon.socket_path == orig_socket
    assert daemon.lock_path == orig_lock
    retry = daemon.client.transition(
        bucket=bucket, bucket_id=bucket_id, key=key, target_class=COLD_CLASS
    )
    assert retry.outcome in {"COMPLETED", "ALREADY_IN_TARGET"}
    assert_s3_object(s3, bucket, key, storage_class=COLD_CLASS, md5_hex=expected_md5)


def test_second_instance_sharing_lock_exits_without_affecting_first(
    s3, bucket_factory, daemon_factory
):
    daemon = daemon_factory()
    inode_before = os.stat(daemon.socket_path).st_ino

    env = dict(os.environ)
    lib_dir = daemon.binary.parent.parent / "lib"
    if lib_dir.is_dir():
        existing = env.get("LD_LIBRARY_PATH", "")
        env["LD_LIBRARY_PATH"] = f"{lib_dir}:{existing}" if existing else str(lib_dir)

    second = subprocess.run(
        [str(daemon.binary), "--config", str(daemon.config_path)],
        env=env,
        capture_output=True,
        timeout=15.0,
    )

    assert second.returncode == 1
    assert "another instance" in second.stderr.decode(errors="replace").lower()

    bucket, bucket_id = bucket_factory("none")
    key = "first-instance-alive"
    _upload_object(s3, bucket, key, b"still-serving")

    client = TransitionClient(str(daemon.socket_path))
    reply = client.discover(bucket=bucket, bucket_id=bucket_id, key=key)
    assert reply.outcome == "DISCOVERED"
    assert os.stat(daemon.socket_path).st_ino == inode_before
