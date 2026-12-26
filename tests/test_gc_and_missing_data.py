# SPDX-License-Identifier: LGPL-2.1-or-later
"""Missing RADOS tail data and concurrent garbage-collection race tests."""

from concurrent.futures import ThreadPoolExecutor
import os
import re

from cluster import COLD_CLASS, assert_s3_object, upload_multipart
from daemon import wait_until


def _select_later_shadow_tail(tail_oids: list[str]) -> str:
    """Select the shadow tail OID with the smallest numeric suffix >= 2."""
    candidates: list[tuple[int, str]] = []
    for oid in tail_oids:
        match = re.search(r"_([0-9]+)$", oid)
        if not match:
            continue
        suffix = int(match.group(1))
        if suffix >= 2:
            candidates.append((suffix, oid))
    if not candidates:
        raise AssertionError(f"no atomic shadow tail with numeric suffix >= 2 in {tail_oids!r}")
    return min(candidates)[1]


def test_missing_atomic_tail_returns_unknown_enoent_without_mutating_object(
    cluster, s3, bucket_factory, daemon_factory
):
    daemon = daemon_factory()
    bucket, bucket_id = bucket_factory("none")
    key = "atomic-missing-tail"
    # 16 MiB atomic object produces multiple RADOS shadow tail objects beyond the head.
    body = os.urandom(16 * 1024 * 1024)
    s3.put_object(Bucket=bucket, Key=key, Body=body)

    disc = daemon.client.discover(bucket=bucket, bucket_id=bucket_id, key=key)
    assert disc.outcome == "DISCOVERED"
    g1 = disc.mtime_ns

    tail_pool, _prefix, tail_oids = cluster.proven_tail_set(bucket, key, layout="atomic")
    target_oid = _select_later_shadow_tail(tail_oids)
    head_before = s3.head_object(Bucket=bucket, Key=key)

    cluster.rados_rm(tail_pool, target_oid)
    stat_after = cluster.rados_stat(tail_pool, target_oid)
    assert stat_after.returncode != 0
    assert "no such file or directory" in stat_after.stderr.decode(errors="replace").lower()

    err_before = daemon.stderr_text()
    resp = daemon.client.transition(
        bucket=bucket,
        bucket_id=bucket_id,
        key=key,
        target_class=COLD_CLASS,
        expected_mtime_ns=g1,
    )
    err_window = daemon.stderr_text()[len(err_before) :]

    assert resp.outcome == "UNKNOWN"
    assert resp.error_code == -2
    assert resp.present
    assert resp.mtime_ns == g1
    assert resp.storage_class == "STANDARD"
    assert daemon.transition_event(resp.job_id)["decision"] == "rc_enoent"
    assert "failed to read object data ret=-2" in err_window

    head_after = s3.head_object(Bucket=bucket, Key=key)
    assert head_after["LastModified"] == head_before["LastModified"]
    assert (head_after.get("StorageClass") or "STANDARD") == "STANDARD"

    retry = daemon.client.transition(
        bucket=bucket,
        bucket_id=bucket_id,
        key=key,
        target_class=COLD_CLASS,
        expected_mtime_ns=g1,
    )
    assert retry.outcome == "UNKNOWN"
    assert retry.error_code == -2
    assert daemon.transition_event(retry.job_id)["decision"] == "rc_enoent"


def test_concurrent_transition_gc_of_old_multipart_tails_returns_unknown_enoent(
    cluster, s3, bucket_factory, daemon_factory
):
    """Pause one transition while another rewrites the object back to STANDARD and GCs old tails.

    Moving the object to COLD and back to STANDARD via a second daemon produces disjoint atomic
    tail objects while keeping the original storage class and mtime, letting the paused request
    hit ENOENT on the purged multipart tails and the retry complete normally.
    """
    daemon1 = daemon_factory(pause_hooks=True)
    daemon2 = daemon_factory()
    bucket, bucket_id = bucket_factory("none")
    key = "multipart-gc-race"
    part_count = 3
    part_size = 5 * 1024 * 1024

    upload_id, _total_size, md5_v1 = upload_multipart(
        s3, bucket, key, part_count=part_count, part_size=part_size
    )
    disc = daemon1.client.discover(bucket=bucket, bucket_id=bucket_id, key=key)
    assert disc.outcome == "DISCOVERED"
    g1 = disc.mtime_ns

    old_pool, old_prefix, old_oids = cluster.proven_tail_set(
        bucket,
        key,
        layout="multipart",
        expected_parts=part_count,
        part_size=part_size,
        upload_id=upload_id,
    )

    daemon1.hooks.arm("pretransition")
    with ThreadPoolExecutor(max_workers=1) as pool:
        main_future = pool.submit(
            daemon1.client.transition,
            bucket=bucket,
            bucket_id=bucket_id,
            key=key,
            target_class=COLD_CLASS,
            expected_mtime_ns=g1,
        )
        daemon1.hooks.wait_reached("pretransition")
        try:
            to_cold = daemon2.client.transition(
                bucket=bucket,
                bucket_id=bucket_id,
                key=key,
                target_class=COLD_CLASS,
                expected_mtime_ns=g1,
            )
            assert to_cold.outcome == "COMPLETED"
            assert daemon2.transition_event(to_cold.job_id)["decision"] == "rc_ok"

            back_to_std = daemon2.client.transition(
                bucket=bucket,
                bucket_id=bucket_id,
                key=key,
                target_class="STANDARD",
                expected_mtime_ns=g1,
            )
            assert back_to_std.outcome == "COMPLETED"
            assert daemon2.transition_event(back_to_std.job_id)["decision"] == "rc_ok"

            _new_pool, new_prefix, new_oids = cluster.proven_tail_set(
                bucket, key, layout="atomic", storage_class="STANDARD"
            )
            assert new_prefix != old_prefix
            assert set(new_oids).isdisjoint(old_oids)

            disc_after = daemon2.client.discover(bucket=bucket, bucket_id=bucket_id, key=key)
            assert disc_after.outcome == "DISCOVERED"
            assert disc_after.mtime_ns == g1
            assert disc_after.storage_class == "STANDARD"
            assert_s3_object(s3, bucket, key, storage_class="STANDARD", md5_hex=md5_v1)

            def all_old_tails_purged() -> bool:
                cluster.gc_process()
                for oid in old_oids:
                    res = cluster.rados_stat(old_pool, oid)
                    if res.returncode == 0:
                        return False
                    stderr = res.stderr.decode(errors="replace").lower()
                    if "no such file or directory" not in stderr:
                        raise RuntimeError(f"unexpected rados stat error for {oid}: {stderr}")
                return True

            wait_until(
                all_old_tails_purged, timeout=15.0, interval=0.5, description="GC of old tails"
            )
            err_before = daemon1.stderr_text()
        finally:
            daemon1.hooks.release("pretransition")
        main_resp = main_future.result(timeout=60)
        err_window = daemon1.stderr_text()[len(err_before) :]

    assert main_resp.outcome != "NOT_FOUND"
    assert main_resp.outcome == "UNKNOWN"
    assert main_resp.error_code == -2
    assert main_resp.mtime_ns == g1
    assert daemon1.transition_event(main_resp.job_id)["decision"] == "rc_enoent"
    assert "failed to read object data ret=-2" in err_window

    assert_s3_object(s3, bucket, key, storage_class="STANDARD", md5_hex=md5_v1)
    retry = daemon1.client.transition(
        bucket=bucket,
        bucket_id=bucket_id,
        key=key,
        target_class=COLD_CLASS,
        expected_mtime_ns=g1,
    )
    assert retry.outcome == "COMPLETED"
    assert daemon1.transition_event(retry.job_id)["decision"] == "rc_ok"
    assert_s3_object(s3, bucket, key, storage_class=COLD_CLASS, md5_hex=md5_v1)
