# SPDX-License-Identifier: LGPL-2.1-or-later
"""Transition behavior without post-transition re-read across index lookup modes."""

from concurrent.futures import ThreadPoolExecutor

import pytest

from cluster import COLD_CLASS, assert_s3_object, latest_version_state, md5_bytes, upload_multipart


@pytest.mark.parametrize("lookup_mode", ["point", "list"])
def test_unversioned_transition_completes_without_postcheck_log(
    s3, bucket_factory, daemon_factory, lookup_mode
):
    daemon = daemon_factory(index_lookup=lookup_mode)
    bucket, bucket_id = bucket_factory("none")
    key = f"nopost-plain-{lookup_mode}"
    body = f"payload-{lookup_mode}".encode()
    s3.put_object(Bucket=bucket, Key=key, Body=body)
    expected_md5 = md5_bytes(body)

    before = daemon.client.discover(bucket=bucket, bucket_id=bucket_id, key=key)
    reply = daemon.client.transition(
        bucket=bucket,
        bucket_id=bucket_id,
        key=key,
        target_class=COLD_CLASS,
        expected_mtime_ns=before.mtime_ns,
    )

    assert reply.outcome == "COMPLETED"
    assert reply.error_code == 0
    event = daemon.transition_event(reply.job_id)
    assert event["decision"] == "rc_ok"
    assert "postcheck_us" not in event
    assert_s3_object(s3, bucket, key, storage_class=COLD_CLASS, md5_hex=expected_md5)


@pytest.mark.parametrize("lookup_mode", ["point", "list"])
def test_versioned_transition_completes_without_postcheck_log(
    s3, bucket_factory, daemon_factory, lookup_mode
):
    daemon = daemon_factory(index_lookup=lookup_mode)
    bucket, bucket_id = bucket_factory("enabled")
    key = f"nopost-versioned-{lookup_mode}"
    body_v1 = f"v1-{lookup_mode}".encode()
    body_v2 = f"v2-{lookup_mode}".encode()
    v1 = s3.put_object(Bucket=bucket, Key=key, Body=body_v1)["VersionId"]
    v2 = s3.put_object(Bucket=bucket, Key=key, Body=body_v2)["VersionId"]

    before = daemon.client.discover(bucket=bucket, bucket_id=bucket_id, key=key, version_id=v1)
    reply = daemon.client.transition(
        bucket=bucket,
        bucket_id=bucket_id,
        key=key,
        version_id=v1,
        target_class=COLD_CLASS,
        expected_mtime_ns=before.mtime_ns,
    )

    assert reply.outcome == "COMPLETED"
    assert reply.error_code == 0
    event = daemon.transition_event(reply.job_id)
    assert event["decision"] == "rc_ok"
    assert "postcheck_us" not in event
    assert_s3_object(
        s3, bucket, key, version_id=v1, storage_class=COLD_CLASS, md5_hex=md5_bytes(body_v1)
    )
    assert_s3_object(
        s3, bucket, key, version_id=v2, storage_class="STANDARD", md5_hex=md5_bytes(body_v2)
    )
    assert latest_version_state(s3, bucket, key) == v2


def test_raced_multipart_transition_classifies_canceled_without_postcheck(
    cluster, s3, bucket_factory, daemon_factory
):
    daemon = daemon_factory(copy_delay_sec=1.0)
    bucket, bucket_id = bucket_factory("none")
    key = "nopost-race"
    upload_multipart(s3, bucket, key)
    marker = cluster.bucket_stats(bucket)["marker"]

    before = daemon.client.discover(bucket=bucket, bucket_id=bucket_id, key=key)
    cold_before = set(cluster.cold_pool_objects_for_marker(marker))
    prev_delays = daemon.copy_delay_count()
    new_body = b"replacement-after-delay"

    with ThreadPoolExecutor(max_workers=1) as pool:
        future = pool.submit(
            daemon.client.transition,
            bucket=bucket,
            bucket_id=bucket_id,
            key=key,
            target_class=COLD_CLASS,
            expected_mtime_ns=before.mtime_ns,
        )
        delay_deadline = daemon.wait_copy_delay(after_count=prev_delays)
        copied_during_delay = set(cluster.cold_pool_objects_for_marker(marker)) - cold_before
        assert copied_during_delay, "expected copied tail objects in COLD pool during copy delay"
        s3.put_object(Bucket=bucket, Key=key, Body=new_body)
        daemon.assert_before_deadline(delay_deadline, "overwrite during copy delay")
        reply = future.result(timeout=60)

    cold_after = set(cluster.cold_pool_objects_for_marker(marker))
    assert reply.outcome == "STALE"
    assert reply.error_code == -125
    event = daemon.transition_event(reply.job_id)
    assert event["decision"] == "rc_canceled"
    assert "postcheck_us" not in event
    assert cold_after == cold_before, "expected canceled copy tails to be cleaned up before return"
    assert_s3_object(s3, bucket, key, storage_class="STANDARD", md5_hex=md5_bytes(new_body))
