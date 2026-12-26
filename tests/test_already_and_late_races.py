# SPDX-License-Identifier: LGPL-2.1-or-later
"""Already-in-target edge cases and late post-transition race tests."""

from concurrent.futures import ThreadPoolExecutor

from cluster import (
    COLD_CLASS,
    assert_s3_object,
    latest_version_state,
    md5_bytes,
)


def test_already_cold_object_overwritten_at_precheck_returns_stale(
    s3, bucket_factory, daemon_factory
):
    daemon = daemon_factory(pause_hooks=True)
    bucket, bucket_id = bucket_factory("none")
    key = "already-cold-overwrite"
    s3.put_object(Bucket=bucket, Key=key, Body=b"already-cold-g1")

    init = daemon.client.transition(
        bucket=bucket, bucket_id=bucket_id, key=key, target_class=COLD_CLASS
    )
    assert init.outcome == "COMPLETED"
    disc = daemon.client.discover(bucket=bucket, bucket_id=bucket_id, key=key)
    g1 = disc.mtime_ns

    new_body = b"already-cold-g2"
    new_md5 = md5_bytes(new_body)

    daemon.hooks.arm("precheck")
    with ThreadPoolExecutor(max_workers=1) as pool:
        future = pool.submit(
            daemon.client.transition,
            bucket=bucket,
            bucket_id=bucket_id,
            key=key,
            target_class=COLD_CLASS,
            expected_mtime_ns=g1,
        )
        daemon.hooks.wait_reached("precheck")
        s3.put_object(Bucket=bucket, Key=key, Body=new_body, StorageClass=COLD_CLASS)
        daemon.hooks.release("precheck")
        resp = future.result(timeout=30)

    assert resp.outcome == "STALE"
    assert daemon.transition_event(resp.job_id)["decision"] == "pre_head_generation_mismatch"
    assert_s3_object(s3, bucket, key, storage_class=COLD_CLASS, md5_hex=new_md5)


def test_already_cold_noncurrent_null_version_is_unsupported(s3, bucket_factory, daemon_factory):
    daemon = daemon_factory()
    bucket, bucket_id = bucket_factory("suspended")
    key = "already-cold-null"
    body = b"already-cold-null-body"
    expected_md5 = md5_bytes(body)
    s3.put_object(Bucket=bucket, Key=key, Body=body)

    init = daemon.client.transition(
        bucket=bucket, bucket_id=bucket_id, key=key, version_id="null", target_class=COLD_CLASS
    )
    assert init.outcome == "COMPLETED"

    s3.put_bucket_versioning(Bucket=bucket, VersioningConfiguration={"Status": "Enabled"})
    v1 = s3.put_object(Bucket=bucket, Key=key, Body=b"already-cold-newer-version")["VersionId"]

    resp = daemon.client.transition(
        bucket=bucket, bucket_id=bucket_id, key=key, version_id="null", target_class=COLD_CLASS
    )
    assert resp.outcome == "UNSUPPORTED"
    assert daemon.transition_event(resp.job_id)["decision"] == "pre_null_noncurrent"
    assert_s3_object(
        s3, bucket, key, version_id="null", storage_class=COLD_CLASS, md5_hex=expected_md5
    )
    assert latest_version_state(s3, bucket, key) == v1


def test_already_in_target_with_real_id_tag_leaves_cold_pool_unchanged(
    cluster, s3, bucket_factory, daemon_factory
):
    daemon = daemon_factory()
    bucket, bucket_id = bucket_factory("none")
    key = "already-in-target-noop"
    body = b"already-in-target-body"
    expected_md5 = md5_bytes(body)
    s3.put_object(Bucket=bucket, Key=key, Body=body)

    init = daemon.client.transition(
        bucket=bucket, bucket_id=bucket_id, key=key, target_class=COLD_CLASS
    )
    assert init.outcome == "COMPLETED"

    marker = cluster.bucket_stats(bucket)["marker"]
    cold_before = cluster.cold_pool_objects_for_marker(marker)

    resp = daemon.client.transition(
        bucket=bucket, bucket_id=bucket_id, key=key, target_class=COLD_CLASS
    )
    cold_after = cluster.cold_pool_objects_for_marker(marker)

    assert resp.outcome == "ALREADY_IN_TARGET"
    assert resp.id_tag_real
    assert daemon.transition_event(resp.job_id)["decision"] == "pre_already_in_target"
    assert cold_after == cold_before
    assert_s3_object(s3, bucket, key, storage_class=COLD_CLASS, md5_hex=expected_md5)


def test_versioned_put_after_post_transition_preserves_both_versions(
    s3, bucket_factory, daemon_factory
):
    daemon = daemon_factory(pause_hooks=True)
    bucket, bucket_id = bucket_factory("enabled")
    key = "late-versioned-put"
    body_v1 = b"late-versioned-put-v1"
    body_v2 = b"late-versioned-put-v2"
    v1 = s3.put_object(Bucket=bucket, Key=key, Body=body_v1)["VersionId"]

    disc = daemon.client.discover(bucket=bucket, bucket_id=bucket_id, key=key, version_id=v1)
    daemon.hooks.arm("post_transition")
    with ThreadPoolExecutor(max_workers=1) as pool:
        future = pool.submit(
            daemon.client.transition,
            bucket=bucket,
            bucket_id=bucket_id,
            key=key,
            version_id=v1,
            target_class=COLD_CLASS,
            expected_mtime_ns=disc.mtime_ns,
        )
        daemon.hooks.wait_reached("post_transition")
        v2 = s3.put_object(Bucket=bucket, Key=key, Body=body_v2)["VersionId"]
        daemon.hooks.release("post_transition")
        resp = future.result(timeout=30)

    assert resp.outcome == "COMPLETED"
    assert daemon.transition_event(resp.job_id)["decision"] == "rc_ok"
    assert_s3_object(
        s3, bucket, key, version_id=v1, storage_class=COLD_CLASS, md5_hex=md5_bytes(body_v1)
    )
    assert_s3_object(
        s3, bucket, key, version_id=v2, storage_class="STANDARD", md5_hex=md5_bytes(body_v2)
    )
    assert latest_version_state(s3, bucket, key) == v2


def test_delete_marker_after_post_transition_preserves_cold_version_and_marker(
    s3, bucket_factory, daemon_factory
):
    daemon = daemon_factory(pause_hooks=True)
    bucket, bucket_id = bucket_factory("enabled")
    key = "late-delete-marker"
    body_v1 = b"late-delete-marker-v1"
    v1 = s3.put_object(Bucket=bucket, Key=key, Body=body_v1)["VersionId"]

    disc = daemon.client.discover(bucket=bucket, bucket_id=bucket_id, key=key, version_id=v1)
    daemon.hooks.arm("post_transition")
    with ThreadPoolExecutor(max_workers=1) as pool:
        future = pool.submit(
            daemon.client.transition,
            bucket=bucket,
            bucket_id=bucket_id,
            key=key,
            version_id=v1,
            target_class=COLD_CLASS,
            expected_mtime_ns=disc.mtime_ns,
        )
        daemon.hooks.wait_reached("post_transition")
        s3.delete_object(Bucket=bucket, Key=key)
        daemon.hooks.release("post_transition")
        resp = future.result(timeout=30)

    assert resp.outcome == "COMPLETED"
    assert daemon.transition_event(resp.job_id)["decision"] == "rc_ok"
    assert_s3_object(
        s3, bucket, key, version_id=v1, storage_class=COLD_CLASS, md5_hex=md5_bytes(body_v1)
    )
    assert latest_version_state(s3, bucket, key) == "delete-marker"
