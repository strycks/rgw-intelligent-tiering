# SPDX-License-Identifier: LGPL-2.1-or-later
"""Concurrent overwrite, delete, and tag races against final publication of multipart objects."""

from concurrent.futures import ThreadPoolExecutor

import pytest

from cluster import (
    COLD_CLASS,
    assert_s3_absent,
    assert_s3_object,
    latest_version_state,
    md5_bytes,
    upload_multipart,
)

COPY_DELAY_SEC = 1.0
VERSIONED_FENCE_XFAIL_REASON = (
    "Ceph v21.2.2 skips RGW_ATTR_ID_TAG fencing for non-empty version instances; "
    "see https://github.com/ceph/ceph/pull/74033"
)


class VersionedFenceDefect(AssertionError):
    """Raised only when a raced exact-version transition reports COMPLETED after an in-time mutation."""


def _assert_tail_only_manifest(
    cluster, bucket: str, key: str, upload_id: str, total_size: int, version_id: str | None = None
) -> None:
    stat = cluster.object_stat(bucket, key, version_id=version_id)
    manifest = stat["manifest"]
    assert manifest["head_size"] == 0
    assert stat["size"] == total_size
    assert manifest["prefix"] == f"{key}.{upload_id}"


def _run_copy_delay_race(cluster, s3, bucket_factory, daemon_factory, versioning, action):
    daemon = daemon_factory(copy_delay_sec=COPY_DELAY_SEC)
    bucket, bucket_id = bucket_factory(versioning)
    key = "multipart-race"
    upload_id, total_size, md5_v1 = upload_multipart(s3, bucket, key)
    version_id = None
    if versioning == "enabled":
        version_id = s3.list_object_versions(Bucket=bucket, Prefix=key)["Versions"][0]["VersionId"]
    marker = cluster.bucket_stats(bucket)["marker"]

    _assert_tail_only_manifest(cluster, bucket, key, upload_id, total_size, version_id=version_id)

    before = daemon.client.discover(
        bucket=bucket, bucket_id=bucket_id, key=key, version_id=version_id
    )
    cold_before = set(cluster.cold_pool_objects_for_marker(marker))
    prev_delays = daemon.copy_delay_count()

    with ThreadPoolExecutor(max_workers=1) as pool:
        future = pool.submit(
            daemon.client.transition,
            bucket=bucket,
            bucket_id=bucket_id,
            key=key,
            version_id=version_id,
            target_class=COLD_CLASS,
            expected_mtime_ns=before.mtime_ns,
        )
        delay_deadline = daemon.wait_copy_delay(after_count=prev_delays)
        copied_during_delay = sorted(set(cluster.cold_pool_objects_for_marker(marker)) - cold_before)
        assert copied_during_delay, "expected copied tail objects in COLD pool during copy delay"
        action_result = action(s3, bucket, key, version_id)
        daemon.assert_before_deadline(delay_deadline, "racing mutation")
        reply = future.result(timeout=60)

    cold_after = set(cluster.cold_pool_objects_for_marker(marker))
    copied_after = sorted(cold_after - cold_before)
    return (
        daemon,
        bucket,
        bucket_id,
        key,
        version_id,
        before.mtime_ns,
        md5_v1,
        reply,
        copied_after,
        action_result,
    )


def test_multipart_transition_without_race_publishes_to_cold(
    cluster, s3, bucket_factory, daemon_factory
):
    daemon = daemon_factory()
    bucket, bucket_id = bucket_factory("none")
    key = "multipart-control"
    upload_id, total_size, md5_v1 = upload_multipart(s3, bucket, key)
    marker = cluster.bucket_stats(bucket)["marker"]
    _assert_tail_only_manifest(cluster, bucket, key, upload_id, total_size)

    before = daemon.client.discover(bucket=bucket, bucket_id=bucket_id, key=key)
    cold_before = set(cluster.cold_pool_objects_for_marker(marker))
    reply = daemon.client.transition(
        bucket=bucket,
        bucket_id=bucket_id,
        key=key,
        target_class=COLD_CLASS,
        expected_mtime_ns=before.mtime_ns,
    )
    copied_after = sorted(set(cluster.cold_pool_objects_for_marker(marker)) - cold_before)

    assert reply.outcome == "COMPLETED"
    assert reply.error_code == 0
    assert reply.mtime_ns == before.mtime_ns
    assert daemon.transition_event(reply.job_id)["decision"] == "rc_ok"
    assert copied_after, "expected copied tail objects in COLD pool"
    assert_s3_object(s3, bucket, key, storage_class=COLD_CLASS, md5_hex=md5_v1)


def test_multipart_overwrite_before_publish_returns_stale_and_preserves_new_object(
    cluster, s3, bucket_factory, daemon_factory
):
    new_body = b"overwritten-generation-data"

    def overwrite(client, bucket, key, _version_id):
        client.put_object(Bucket=bucket, Key=key, Body=new_body)
        return md5_bytes(new_body)

    daemon, bucket, bucket_id, key, _, mtime_v1, _, reply, copied_after, new_md5 = (
        _run_copy_delay_race(cluster, s3, bucket_factory, daemon_factory, "none", overwrite)
    )

    assert reply.outcome == "STALE"
    assert reply.error_code == -125
    assert daemon.transition_event(reply.job_id)["decision"] == "rc_canceled"
    assert not copied_after, "expected canceled copy tails to be cleaned up before return"
    assert_s3_object(s3, bucket, key, storage_class="STANDARD", md5_hex=new_md5)

    retry = daemon.client.transition(
        bucket=bucket,
        bucket_id=bucket_id,
        key=key,
        target_class=COLD_CLASS,
        expected_mtime_ns=mtime_v1,
    )
    assert retry.outcome == "STALE"
    assert daemon.transition_event(retry.job_id)["decision"] == "pre_expected_mtime_mismatch"


def test_multipart_delete_before_publish_returns_stale_for_plain_object(
    cluster, s3, bucket_factory, daemon_factory
):
    def delete_key(client, bucket, key, _version_id):
        client.delete_object(Bucket=bucket, Key=key)

    daemon, bucket, bucket_id, key, _, _, _, reply, copied_after, _ = _run_copy_delay_race(
        cluster, s3, bucket_factory, daemon_factory, "none", delete_key
    )

    assert reply.outcome == "STALE"
    assert reply.error_code == -125
    assert daemon.transition_event(reply.job_id)["decision"] == "rc_canceled"
    assert not copied_after, "expected canceled copy tails to be cleaned up before return"
    assert_s3_absent(s3, bucket, key)

    rediscover = daemon.client.discover(bucket=bucket, bucket_id=bucket_id, key=key)
    assert rediscover.outcome == "NOT_FOUND"


@pytest.mark.xfail(
    strict=True, raises=VersionedFenceDefect, reason=VERSIONED_FENCE_XFAIL_REASON
)
def test_multipart_delete_before_publish_returns_stale_for_exact_version(
    cluster, s3, bucket_factory, daemon_factory
):
    def delete_version(client, bucket, key, version_id):
        client.delete_object(Bucket=bucket, Key=key, VersionId=version_id)

    daemon, bucket, bucket_id, key, version_id, _, _, reply, copied_after, _ = (
        _run_copy_delay_race(
            cluster, s3, bucket_factory, daemon_factory, "enabled", delete_version
        )
    )

    if reply.outcome == "COMPLETED":
        raise VersionedFenceDefect(
            f"expected STALE after in-time delete of version {version_id}, got COMPLETED"
        )
    assert reply.outcome == "STALE"
    assert reply.error_code == -125
    assert daemon.transition_event(reply.job_id)["decision"] == "rc_canceled"
    assert not copied_after, "expected canceled copy tails to be cleaned up before return"
    assert_s3_absent(s3, bucket, key, version_id=version_id)

    rediscover = daemon.client.discover(
        bucket=bucket, bucket_id=bucket_id, key=key, version_id=version_id
    )
    assert rediscover.outcome == "NOT_FOUND"


def test_multipart_new_version_does_not_race_older_version_transition(
    cluster, s3, bucket_factory, daemon_factory
):
    new_body = b"newer-version-body"

    def put_new_version(client, bucket, key, _version_id):
        resp = client.put_object(Bucket=bucket, Key=key, Body=new_body)
        return resp["VersionId"], md5_bytes(new_body)

    daemon, bucket, _, key, v1, mtime_v1, md5_v1, reply, copied_after, (v2, md5_v2) = (
        _run_copy_delay_race(
            cluster, s3, bucket_factory, daemon_factory, "enabled", put_new_version
        )
    )

    assert reply.outcome == "COMPLETED"
    assert reply.error_code == 0
    assert reply.mtime_ns == mtime_v1
    assert daemon.transition_event(reply.job_id)["decision"] == "rc_ok"
    assert copied_after, "expected copied tail objects in COLD pool"
    assert_s3_object(s3, bucket, key, version_id=v1, storage_class=COLD_CLASS, md5_hex=md5_v1)
    assert_s3_object(s3, bucket, key, version_id=v2, storage_class="STANDARD", md5_hex=md5_v2)
    assert latest_version_state(s3, bucket, key) == v2


def test_multipart_tag_change_before_publish_returns_stale_for_plain_object(
    cluster, s3, bucket_factory, daemon_factory
):
    new_tags = [{"Key": "env", "Value": "updated"}]

    def retag(client, bucket, key, _version_id):
        client.put_object_tagging(Bucket=bucket, Key=key, Tagging={"TagSet": new_tags})

    daemon, bucket, _, key, _, _, md5_v1, reply, copied_after, _ = _run_copy_delay_race(
        cluster, s3, bucket_factory, daemon_factory, "none", retag
    )

    assert reply.outcome == "STALE"
    assert reply.error_code == -125
    assert daemon.transition_event(reply.job_id)["decision"] == "rc_canceled"
    assert not copied_after, "expected canceled copy tails to be cleaned up before return"
    assert_s3_object(s3, bucket, key, storage_class="STANDARD", md5_hex=md5_v1)
    assert s3.get_object_tagging(Bucket=bucket, Key=key)["TagSet"] == new_tags


@pytest.mark.xfail(
    strict=True, raises=VersionedFenceDefect, reason=VERSIONED_FENCE_XFAIL_REASON
)
def test_multipart_tag_change_before_publish_returns_stale_for_exact_version(
    cluster, s3, bucket_factory, daemon_factory
):
    new_tags = [{"Key": "env", "Value": "updated"}]

    def retag_version(client, bucket, key, version_id):
        client.put_object_tagging(
            Bucket=bucket, Key=key, VersionId=version_id, Tagging={"TagSet": new_tags}
        )

    daemon, bucket, _, key, version_id, _, md5_v1, reply, copied_after, _ = _run_copy_delay_race(
        cluster, s3, bucket_factory, daemon_factory, "enabled", retag_version
    )

    if reply.outcome == "COMPLETED":
        raise VersionedFenceDefect(
            f"expected STALE after in-time tag change of version {version_id}, got COMPLETED"
        )
    assert reply.outcome == "STALE"
    assert reply.error_code == -125
    assert daemon.transition_event(reply.job_id)["decision"] == "rc_canceled"
    assert not copied_after, "expected canceled copy tails to be cleaned up before return"
    assert_s3_object(
        s3, bucket, key, version_id=version_id, storage_class="STANDARD", md5_hex=md5_v1
    )
    assert (
        s3.get_object_tagging(Bucket=bucket, Key=key, VersionId=version_id)["TagSet"] == new_tags
    )
