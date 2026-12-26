# SPDX-License-Identifier: LGPL-2.1-or-later
"""Mutations occurring after native transition returns, while paused at post_transition."""

from concurrent.futures import ThreadPoolExecutor

from cluster import (
    COLD_CLASS,
    assert_s3_absent,
    assert_s3_object,
    latest_version_state,
    md5_bytes,
)


def _run_post_hook_race(s3, bucket_factory, daemon_factory, versioning, body, action):
    daemon = daemon_factory(pause_hooks=True)
    bucket, bucket_id = bucket_factory(versioning)
    key = "post-hook-object"
    put_resp = s3.put_object(Bucket=bucket, Key=key, Body=body)
    version_id = put_resp.get("VersionId") if versioning == "enabled" else None
    md5_v1 = md5_bytes(body)

    before = daemon.client.discover(
        bucket=bucket, bucket_id=bucket_id, key=key, version_id=version_id
    )

    daemon.hooks.arm("post_transition")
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
        daemon.hooks.wait_reached("post_transition")
        action_result = action(s3, bucket, key, version_id)
        daemon.hooks.release("post_transition")
        reply = future.result(timeout=30)

    return daemon, bucket, bucket_id, key, version_id, before.mtime_ns, md5_v1, reply, action_result


def test_post_transition_pause_without_mutation_completes(s3, bucket_factory, daemon_factory):
    daemon, bucket, _, key, _, mtime_v1, md5_v1, reply, _ = _run_post_hook_race(
        s3, bucket_factory, daemon_factory, "none", b"post-control", lambda *_: None
    )

    assert reply.outcome == "COMPLETED"
    assert reply.mtime_ns == mtime_v1
    assert daemon.transition_event(reply.job_id)["decision"] == "rc_ok"
    assert_s3_object(s3, bucket, key, storage_class=COLD_CLASS, md5_hex=md5_v1)


def test_overwrite_with_standard_after_transition_preserves_new_object(
    s3, bucket_factory, daemon_factory
):
    new_body = b"post-overwrite-standard"

    def overwrite(client, bucket, key, _vid):
        client.put_object(Bucket=bucket, Key=key, Body=new_body)
        return md5_bytes(new_body)

    daemon, bucket, bucket_id, key, _, mtime_v1, _, reply, md5_v2 = _run_post_hook_race(
        s3, bucket_factory, daemon_factory, "none", b"before-overwrite", overwrite
    )

    assert reply.outcome == "COMPLETED"
    assert reply.mtime_ns == mtime_v1
    assert reply.id_tag_real
    assert reply.storage_class == COLD_CLASS
    assert daemon.transition_event(reply.job_id)["decision"] == "rc_ok"
    assert_s3_object(s3, bucket, key, storage_class="STANDARD", md5_hex=md5_v2)

    retry = daemon.client.transition(
        bucket=bucket,
        bucket_id=bucket_id,
        key=key,
        target_class=COLD_CLASS,
        expected_mtime_ns=mtime_v1,
    )
    assert retry.outcome == "STALE"
    assert daemon.transition_event(retry.job_id)["decision"] == "pre_expected_mtime_mismatch"


def test_overwrite_with_cold_after_transition_preserves_new_object(
    s3, bucket_factory, daemon_factory
):
    new_body = b"post-overwrite-cold"

    def overwrite(client, bucket, key, _vid):
        client.put_object(Bucket=bucket, Key=key, Body=new_body, StorageClass=COLD_CLASS)
        return md5_bytes(new_body)

    daemon, bucket, bucket_id, key, _, mtime_v1, _, reply, md5_v2 = _run_post_hook_race(
        s3, bucket_factory, daemon_factory, "none", b"before-overwrite-cold", overwrite
    )

    assert reply.outcome == "COMPLETED"
    assert reply.mtime_ns == mtime_v1
    assert reply.id_tag_real
    assert reply.storage_class == COLD_CLASS
    assert daemon.transition_event(reply.job_id)["decision"] == "rc_ok"
    assert_s3_object(s3, bucket, key, storage_class=COLD_CLASS, md5_hex=md5_v2)

    retry = daemon.client.transition(
        bucket=bucket,
        bucket_id=bucket_id,
        key=key,
        target_class=COLD_CLASS,
        expected_mtime_ns=mtime_v1,
    )
    assert retry.outcome == "STALE"
    assert daemon.transition_event(retry.job_id)["decision"] == "pre_expected_mtime_mismatch"


def test_suspended_overwrite_with_cold_after_transition_preserves_null_version(
    s3, bucket_factory, daemon_factory
):
    new_body = b"post-overwrite-suspended-cold"

    def overwrite(client, bucket, key, _vid):
        client.put_object(Bucket=bucket, Key=key, Body=new_body, StorageClass=COLD_CLASS)
        return md5_bytes(new_body)

    daemon, bucket, bucket_id, key, _, mtime_v1, _, reply, md5_v2 = _run_post_hook_race(
        s3, bucket_factory, daemon_factory, "suspended", b"before-suspended-overwrite", overwrite
    )

    assert reply.outcome == "COMPLETED"
    assert reply.mtime_ns == mtime_v1
    assert reply.id_tag_real
    assert reply.storage_class == COLD_CLASS
    assert daemon.transition_event(reply.job_id)["decision"] == "rc_ok"
    assert_s3_object(s3, bucket, key, version_id="null", storage_class=COLD_CLASS, md5_hex=md5_v2)
    assert latest_version_state(s3, bucket, key) == "null"

    retry = daemon.client.transition(
        bucket=bucket,
        bucket_id=bucket_id,
        key=key,
        target_class=COLD_CLASS,
        expected_mtime_ns=mtime_v1,
    )
    assert retry.outcome == "STALE"
    assert daemon.transition_event(retry.job_id)["decision"] == "pre_expected_mtime_mismatch"


def test_new_version_after_versioned_transition_leaves_both_versions_intact(
    s3, bucket_factory, daemon_factory
):
    new_body = b"version-two-body"

    def put_v2(client, bucket, key, _vid):
        resp = client.put_object(Bucket=bucket, Key=key, Body=new_body)
        return resp["VersionId"], md5_bytes(new_body)

    daemon, bucket, _, key, v1, _, md5_v1, reply, (v2, md5_v2) = _run_post_hook_race(
        s3, bucket_factory, daemon_factory, "enabled", b"version-one-body", put_v2
    )

    assert reply.outcome == "COMPLETED"
    assert daemon.transition_event(reply.job_id)["decision"] == "rc_ok"
    assert_s3_object(s3, bucket, key, version_id=v1, storage_class=COLD_CLASS, md5_hex=md5_v1)
    assert_s3_object(s3, bucket, key, version_id=v2, storage_class="STANDARD", md5_hex=md5_v2)
    assert latest_version_state(s3, bucket, key) == v2


def test_delete_exact_version_after_transition_leaves_version_absent(
    s3, bucket_factory, daemon_factory
):
    def delete_v1(client, bucket, key, vid):
        client.delete_object(Bucket=bucket, Key=key, VersionId=vid)

    daemon, bucket, _, key, v1, _, _, reply, _ = _run_post_hook_race(
        s3, bucket_factory, daemon_factory, "enabled", b"version-to-delete", delete_v1
    )

    assert reply.outcome == "COMPLETED"
    assert daemon.transition_event(reply.job_id)["decision"] == "rc_ok"
    assert_s3_absent(s3, bucket, key, version_id=v1)


def test_delete_plain_object_after_transition_leaves_object_absent(
    s3, bucket_factory, daemon_factory
):
    def delete_key(client, bucket, key, _vid):
        client.delete_object(Bucket=bucket, Key=key)

    daemon, bucket, _, key, _, _, _, reply, _ = _run_post_hook_race(
        s3, bucket_factory, daemon_factory, "none", b"plain-to-delete", delete_key
    )

    assert reply.outcome == "COMPLETED"
    assert daemon.transition_event(reply.job_id)["decision"] == "rc_ok"
    assert_s3_absent(s3, bucket, key)
