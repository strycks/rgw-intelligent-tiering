# SPDX-License-Identifier: LGPL-2.1-or-later
"""Null version identity, deletion races, and raw-head probe tests."""

from concurrent.futures import ThreadPoolExecutor

from cluster import (
    COLD_CLASS,
    assert_s3_absent,
    assert_s3_object,
    latest_version_state,
    md5_bytes,
    parse_ceph_mtime_ns,
)

REQUIRED_PROBE_INT_FIELDS = (
    "r",
    "exists",
    "is_olh",
    "head_mtime_ns",
    "index_mtime_ns",
    "head_size",
    "index_size",
)
REQUIRED_PROBE_STR_FIELDS = ("head_class", "index_class")


def _parse_probe_line(stderr_before: str, stderr_after: str) -> dict[str, str]:
    new_text = stderr_after[len(stderr_before) :]
    matches = [line for line in new_text.splitlines() if "null-raw-head-probe" in line]
    assert matches, f"expected null-raw-head-probe line in stderr slice: {new_text!r}"
    fields: dict[str, str] = {}
    for part in matches[-1].split():
        if "=" in part:
            key, val = part.split("=", 1)
            fields[key] = val
    for name in REQUIRED_PROBE_INT_FIELDS:
        assert name in fields, f"missing probe field {name!r} in {matches[-1]!r}"
        int(fields[name])
    for name in REQUIRED_PROBE_STR_FIELDS:
        assert name in fields, f"missing probe field {name!r} in {matches[-1]!r}"
    return fields


def test_discover_noncurrent_null_under_delete_marker_matches_head_mtime(
    s3, bucket_factory, daemon_factory
):
    daemon = daemon_factory()
    bucket, bucket_id = bucket_factory("none")
    key = "null-under-marker"
    body = b"null-under-marker-body"
    s3.put_object(Bucket=bucket, Key=key, Body=body)
    expected_md5 = md5_bytes(body)

    s3.put_bucket_versioning(Bucket=bucket, VersioningConfiguration={"Status": "Enabled"})
    s3.delete_object(Bucket=bucket, Key=key)

    resp = daemon.client.discover(bucket=bucket, bucket_id=bucket_id, key=key)
    assert resp.outcome == "DISCOVERED"
    assert resp.present
    assert not resp.id_tag_real
    assert not resp.is_current

    head_null = s3.head_object(Bucket=bucket, Key=key, VersionId="null")
    s3_null_ns = parse_ceph_mtime_ns(head_null["LastModified"].isoformat())
    assert resp.mtime_ns // 1_000_000_000 == s3_null_ns // 1_000_000_000

    assert_s3_object(
        s3, bucket, key, version_id="null", storage_class="STANDARD", md5_hex=expected_md5
    )
    assert latest_version_state(s3, bucket, key) == "delete-marker"


def test_transition_noncurrent_null_under_delete_marker_is_unsupported(
    s3, bucket_factory, daemon_factory
):
    daemon = daemon_factory()
    bucket, bucket_id = bucket_factory("none")
    key = "null-under-marker-transition"
    body = b"null-under-marker-transition-body"
    s3.put_object(Bucket=bucket, Key=key, Body=body)
    expected_md5 = md5_bytes(body)

    s3.put_bucket_versioning(Bucket=bucket, VersioningConfiguration={"Status": "Enabled"})
    s3.delete_object(Bucket=bucket, Key=key)

    resp = daemon.client.transition(
        bucket=bucket, bucket_id=bucket_id, key=key, target_class=COLD_CLASS
    )
    assert resp.outcome == "UNSUPPORTED"
    assert resp.error_code == -95
    assert daemon.transition_event(resp.job_id)["decision"] == "pre_null_noncurrent"

    assert_s3_object(
        s3, bucket, key, version_id="null", storage_class="STANDARD", md5_hex=expected_md5
    )
    assert latest_version_state(s3, bucket, key) == "delete-marker"


def test_discover_null_raced_by_delete_marker_reports_noncurrent(
    s3, bucket_factory, daemon_factory
):
    daemon = daemon_factory(pause_hooks=True)
    bucket, bucket_id = bucket_factory("suspended")
    key = "null-discover-delete-race"
    body = b"null-discover-delete-race-body"
    s3.put_object(Bucket=bucket, Key=key, Body=body)
    expected_md5 = md5_bytes(body)
    s3.put_bucket_versioning(Bucket=bucket, VersioningConfiguration={"Status": "Enabled"})

    daemon.hooks.arm("discover")
    with ThreadPoolExecutor(max_workers=1) as pool:
        future = pool.submit(daemon.client.discover, bucket=bucket, bucket_id=bucket_id, key=key)
        daemon.hooks.wait_reached("discover")
        s3.delete_object(Bucket=bucket, Key=key)
        daemon.hooks.release("discover")
        resp = future.result(timeout=30)

    assert resp.outcome == "DISCOVERED"
    assert not resp.is_current
    assert "non-current" in resp.message.lower()
    assert_s3_object(
        s3, bucket, key, version_id="null", storage_class="STANDARD", md5_hex=expected_md5
    )
    assert latest_version_state(s3, bucket, key) == "delete-marker"


def test_transition_null_raced_at_precheck_by_delete_marker_is_unsupported(
    s3, bucket_factory, daemon_factory
):
    daemon = daemon_factory(pause_hooks=True)
    bucket, bucket_id = bucket_factory("suspended")
    key = "null-precheck-delete-race"
    body = b"null-precheck-delete-race-body"
    s3.put_object(Bucket=bucket, Key=key, Body=body)
    expected_md5 = md5_bytes(body)
    s3.put_bucket_versioning(Bucket=bucket, VersioningConfiguration={"Status": "Enabled"})

    daemon.hooks.arm("precheck")
    with ThreadPoolExecutor(max_workers=1) as pool:
        future = pool.submit(
            daemon.client.transition,
            bucket=bucket,
            bucket_id=bucket_id,
            key=key,
            target_class=COLD_CLASS,
        )
        daemon.hooks.wait_reached("precheck")
        s3.delete_object(Bucket=bucket, Key=key)
        daemon.hooks.release("precheck")
        resp = future.result(timeout=30)

    assert resp.outcome == "UNSUPPORTED"
    assert daemon.transition_event(resp.job_id)["decision"] == "pre_null_noncurrent"
    assert_s3_object(
        s3, bucket, key, version_id="null", storage_class="STANDARD", md5_hex=expected_md5
    )
    assert latest_version_state(s3, bucket, key) == "delete-marker"


def test_transition_null_raced_after_transition_by_delete_marker_completes_then_rejects_retry(
    s3, bucket_factory, daemon_factory
):
    daemon = daemon_factory(pause_hooks=True)
    bucket, bucket_id = bucket_factory("suspended")
    key = "null-post-delete-race"
    body = b"null-post-delete-race-body"
    s3.put_object(Bucket=bucket, Key=key, Body=body)
    expected_md5 = md5_bytes(body)
    s3.put_bucket_versioning(Bucket=bucket, VersioningConfiguration={"Status": "Enabled"})

    daemon.hooks.arm("post_transition")
    with ThreadPoolExecutor(max_workers=1) as pool:
        future = pool.submit(
            daemon.client.transition,
            bucket=bucket,
            bucket_id=bucket_id,
            key=key,
            target_class=COLD_CLASS,
        )
        daemon.hooks.wait_reached("post_transition")
        s3.delete_object(Bucket=bucket, Key=key)
        daemon.hooks.release("post_transition")
        resp = future.result(timeout=30)

    assert resp.outcome == "COMPLETED"
    assert daemon.transition_event(resp.job_id)["decision"] == "rc_ok"
    assert_s3_object(
        s3, bucket, key, version_id="null", storage_class=COLD_CLASS, md5_hex=expected_md5
    )

    retry = daemon.client.transition(
        bucket=bucket, bucket_id=bucket_id, key=key, target_class=COLD_CLASS
    )
    assert retry.outcome == "UNSUPPORTED"
    assert daemon.transition_event(retry.job_id)["decision"] == "pre_null_noncurrent"
    assert latest_version_state(s3, bucket, key) == "delete-marker"


def test_deleted_null_version_behind_newer_version_returns_not_found(
    s3, bucket_factory, daemon_factory
):
    daemon = daemon_factory()
    bucket, bucket_id = bucket_factory("suspended")
    key = "deleted-null-behind-version"
    s3.put_object(Bucket=bucket, Key=key, Body=b"null-before-delete")
    s3.put_bucket_versioning(Bucket=bucket, VersioningConfiguration={"Status": "Enabled"})
    s3.put_object(Bucket=bucket, Key=key, Body=b"newer-version")
    s3.delete_object(Bucket=bucket, Key=key, VersionId="null")

    disc = daemon.client.discover(bucket=bucket, bucket_id=bucket_id, key=key, version_id="null")
    trans = daemon.client.transition(
        bucket=bucket, bucket_id=bucket_id, key=key, version_id="null", target_class=COLD_CLASS
    )

    assert disc.outcome == "NOT_FOUND"
    assert trans.outcome == "NOT_FOUND"
    assert daemon.transition_event(trans.job_id)["decision"] == "pre_entry_not_found"
    assert_s3_absent(s3, bucket, key, version_id="null")


def test_unversioned_delete_in_suspended_bucket_replaces_null_with_delete_marker(
    s3, bucket_factory, daemon_factory
):
    daemon = daemon_factory()
    bucket, bucket_id = bucket_factory("suspended")
    key = "suspended-null-delete-marker"
    s3.put_object(Bucket=bucket, Key=key, Body=b"suspended-null-body")
    s3.delete_object(Bucket=bucket, Key=key)

    disc = daemon.client.discover(bucket=bucket, bucket_id=bucket_id, key=key, version_id="null")
    trans = daemon.client.transition(
        bucket=bucket, bucket_id=bucket_id, key=key, version_id="null", target_class=COLD_CLASS
    )

    assert disc.outcome == "NOT_FOUND"
    assert trans.outcome == "NOT_FOUND"
    assert daemon.transition_event(trans.job_id)["decision"] == "pre_entry_not_found"
    assert_s3_absent(s3, bucket, key, version_id="null")
    assert latest_version_state(s3, bucket, key) == "delete-marker"


def test_transition_plain_object_deleted_at_precheck_returns_not_found(
    s3, bucket_factory, daemon_factory
):
    daemon = daemon_factory(pause_hooks=True)
    bucket, bucket_id = bucket_factory("none")
    key = "plain-precheck-delete"
    s3.put_object(Bucket=bucket, Key=key, Body=b"plain-precheck-delete-body")

    daemon.hooks.arm("precheck")
    with ThreadPoolExecutor(max_workers=1) as pool:
        future = pool.submit(
            daemon.client.transition,
            bucket=bucket,
            bucket_id=bucket_id,
            key=key,
            target_class=COLD_CLASS,
        )
        daemon.hooks.wait_reached("precheck")
        s3.delete_object(Bucket=bucket, Key=key)
        daemon.hooks.release("precheck")
        resp = future.result(timeout=30)

    assert resp.outcome == "NOT_FOUND"
    assert daemon.transition_event(resp.job_id)["decision"] == "pre_state_not_found"
    assert_s3_absent(s3, bucket, key)


def test_raw_head_probe_for_cold_noncurrent_null_version(s3, bucket_factory, daemon_factory):
    """Cold non-current null version is probed without following OLH."""
    daemon = daemon_factory(
        pause_hooks=True, extra_env={"RGW_TIER_TRANSITIOND_TEST_NULL_RAW_HEAD_PROBE": "1"}
    )
    bucket, bucket_id = bucket_factory("none")
    key = "probe-cold-noncurrent-null"
    body = b"probe-cold-null-body"
    s3.put_object(Bucket=bucket, Key=key, Body=body)

    init = daemon.client.transition(
        bucket=bucket, bucket_id=bucket_id, key=key, target_class=COLD_CLASS
    )
    assert init.outcome == "COMPLETED"

    s3.put_bucket_versioning(Bucket=bucket, VersioningConfiguration={"Status": "Enabled"})
    s3.put_object(Bucket=bucket, Key=key, Body=b"newer-version-body")

    before_err = daemon.stderr_text()
    resp = daemon.client.discover(bucket=bucket, bucket_id=bucket_id, key=key)
    after_err = daemon.stderr_text()

    assert resp.outcome == "DISCOVERED"
    assert not resp.is_current
    assert not resp.id_tag_real
    assert resp.storage_class == COLD_CLASS
    assert "non-current" in resp.message.lower()
    probe = _parse_probe_line(before_err, after_err)
    assert probe["index_class"] == COLD_CLASS


def test_raw_head_probe_for_null_directly_under_delete_marker(s3, bucket_factory, daemon_factory):
    """Non-current null version directly under a delete marker emits a valid raw-head probe."""
    daemon = daemon_factory(
        pause_hooks=True, extra_env={"RGW_TIER_TRANSITIOND_TEST_NULL_RAW_HEAD_PROBE": "1"}
    )
    bucket, bucket_id = bucket_factory("none")
    key = "probe-null-under-marker"
    s3.put_object(Bucket=bucket, Key=key, Body=b"probe-marker-null-body")
    s3.put_bucket_versioning(Bucket=bucket, VersioningConfiguration={"Status": "Enabled"})
    s3.delete_object(Bucket=bucket, Key=key)

    before_err = daemon.stderr_text()
    resp = daemon.client.discover(bucket=bucket, bucket_id=bucket_id, key=key)
    after_err = daemon.stderr_text()

    assert resp.outcome == "DISCOVERED"
    assert not resp.is_current
    assert not resp.id_tag_real
    assert "non-current" in resp.message.lower()
    probe = _parse_probe_line(before_err, after_err)
    assert probe["index_class"] == "STANDARD"


def test_raw_head_probe_across_olh_mutations(s3, bucket_factory, daemon_factory):
    """Non-current null version emits valid raw-head probes from initial version through OLH edits."""
    daemon = daemon_factory(
        pause_hooks=True, extra_env={"RGW_TIER_TRANSITIOND_TEST_NULL_RAW_HEAD_PROBE": "1"}
    )
    bucket, bucket_id = bucket_factory("none")
    key = "probe-olh-mutations"
    s3.put_object(Bucket=bucket, Key=key, Body=b"probe-olh-null-body")
    s3.put_bucket_versioning(Bucket=bucket, VersioningConfiguration={"Status": "Enabled"})
    s3.put_object(Bucket=bucket, Key=key, Body=b"probe-olh-v1")

    def check_discover() -> dict[str, str]:
        before_err = daemon.stderr_text()
        resp = daemon.client.discover(bucket=bucket, bucket_id=bucket_id, key=key)
        after_err = daemon.stderr_text()
        assert resp.outcome == "DISCOVERED"
        assert not resp.is_current
        assert not resp.id_tag_real
        assert "non-current" in resp.message.lower()
        return _parse_probe_line(before_err, after_err)

    check_discover()

    v2 = s3.put_object(Bucket=bucket, Key=key, Body=b"probe-olh-v2")["VersionId"]
    check_discover()

    s3.delete_object(Bucket=bucket, Key=key, VersionId=v2)
    check_discover()

    s3.put_object(Bucket=bucket, Key=key, Body=b"probe-olh-v3")
    check_discover()

    s3.delete_object(Bucket=bucket, Key=key)
    check_discover()
