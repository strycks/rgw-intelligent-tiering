# SPDX-License-Identifier: LGPL-2.1-or-later
"""Index point vs ordered list lookup parity and fallback path tests."""

from collections.abc import Callable
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import subprocess
from typing import Any
import uuid

import pytest

from cluster import COLD_CLASS, assert_s3_object
from daemon import DaemonHandle
from transition_client import Response

COMPARE_FIELDS = (
    "outcome",
    "error_code",
    "mtime_ns",
    "olh_epoch",
    "size",
    "storage_class",
    "message",
    "snapshot_flags",
    "present",
    "id_tag_real",
    "is_current",
)


def _response_snapshot(resp: Response) -> dict[str, Any]:
    return {field: getattr(resp, field) for field in COMPARE_FIELDS}


def _run_pending_tool(
    pending_tool_bin: Path,
    cfg_path: Path,
    bucket: str,
    bucket_id: str,
    key: str,
    tag: str,
    action: str,
) -> subprocess.CompletedProcess[bytes]:
    env = dict(os.environ)
    lib_dir = pending_tool_bin.parent.parent / "lib"
    if lib_dir.is_dir():
        existing = env.get("LD_LIBRARY_PATH", "")
        env["LD_LIBRARY_PATH"] = f"{lib_dir}:{existing}" if existing else str(lib_dir)
    return subprocess.run(
        [
            str(pending_tool_bin),
            "--config",
            str(cfg_path),
            "--bucket",
            bucket,
            "--bucket-id",
            bucket_id,
            "--object",
            key,
            "--tag",
            tag,
            action,
        ],
        env=env,
        capture_output=True,
        timeout=30.0,
    )


def _compare_point_and_list(
    daemon_factory: Callable[..., DaemonHandle],
    bucket: str,
    bucket_id: str,
    variants: list[tuple[str, str, str | None, str, str | None]],
    *,
    before_point: Callable[[], None] | None = None,
) -> dict[str, Response]:
    """Run each variant against point and list daemons and assert identical responses and paths.

    Each variant is (name, key, version_id, expected_point_path, expected_outcome_or_none).
    """
    point_daemon = daemon_factory(index_lookup="point", log_discover=True)
    if before_point is not None:
        before_point()
    point_results: dict[str, tuple[Response, str]] = {}
    for name, key, version_id, _exp_path, _exp_outcome in variants:
        resp = point_daemon.client.discover(
            bucket=bucket,
            bucket_id=bucket_id,
            key=key,
            version_id=version_id,
            job_id=f"point-{name}",
        )
        ev = point_daemon.discover_event(resp.job_id)
        point_results[name] = (resp, ev["lookup"])
    point_daemon.stop()

    list_daemon = daemon_factory(index_lookup="list", log_discover=True)
    list_results: dict[str, tuple[Response, str]] = {}
    for name, key, version_id, _exp_path, _exp_outcome in variants:
        resp = list_daemon.client.discover(
            bucket=bucket,
            bucket_id=bucket_id,
            key=key,
            version_id=version_id,
            job_id=f"list-{name}",
        )
        ev = list_daemon.discover_event(resp.job_id)
        list_results[name] = (resp, ev["lookup"])
    list_daemon.stop()

    out: dict[str, Response] = {}
    for name, _key, _version_id, exp_path, exp_outcome in variants:
        p_resp, p_path = point_results[name]
        l_resp, l_path = list_results[name]
        assert _response_snapshot(p_resp) == _response_snapshot(l_resp), (
            f"variant {name}: point={_response_snapshot(p_resp)} != "
            f"list={_response_snapshot(l_resp)}"
        )
        assert p_path == exp_path, f"variant {name}: point lookup={p_path!r}, expected {exp_path!r}"
        assert l_path == "list", f"variant {name}: list lookup={l_path!r}, expected 'list'"
        if exp_outcome is not None:
            assert p_resp.outcome == exp_outcome, (
                f"variant {name}: outcome={p_resp.outcome!r}, expected {exp_outcome!r}"
            )
        out[name] = p_resp
    return out


def test_lookup_plain_present_and_missing(s3, bucket_factory, daemon_factory):
    bucket, bucket_id = bucket_factory("none")
    s3.put_object(Bucket=bucket, Key="plain-a", Body=b"content-a")

    _compare_point_and_list(
        daemon_factory,
        bucket,
        bucket_id,
        [
            ("a", "plain-a", None, "point", "DISCOVERED"),
            ("missing", "plain-missing", None, "fallback_absent", "NOT_FOUND"),
        ],
    )


def test_lookup_leading_underscore_keys(s3, bucket_factory, daemon_factory):
    bucket, bucket_id = bucket_factory("none")
    s3.put_object(Bucket=bucket, Key="_leading-a", Body=b"content-_a")
    s3.put_object(Bucket=bucket, Key="__leading-b", Body=b"content-__b")

    _compare_point_and_list(
        daemon_factory,
        bucket,
        bucket_id,
        [
            ("a", "_leading-a", None, "point", "DISCOVERED"),
            ("b", "__leading-b", None, "point", "DISCOVERED"),
        ],
    )


def test_lookup_versioned_object_versions_and_empty_version(s3, bucket_factory, daemon_factory):
    bucket, bucket_id = bucket_factory("enabled")
    v1 = s3.put_object(Bucket=bucket, Key="versioned-a", Body=b"content-v1")["VersionId"]
    v2 = s3.put_object(Bucket=bucket, Key="versioned-a", Body=b"content-v2")["VersionId"]
    v3 = s3.put_object(Bucket=bucket, Key="versioned-a", Body=b"content-v3")["VersionId"]

    res = _compare_point_and_list(
        daemon_factory,
        bucket,
        bucket_id,
        [
            ("v1", "versioned-a", v1, "point", "DISCOVERED"),
            ("v2", "versioned-a", v2, "point", "DISCOVERED"),
            ("v3", "versioned-a", v3, "point", "DISCOVERED"),
            ("empty", "versioned-a", None, "fallback_absent", "NOT_FOUND"),
        ],
    )
    assert res["v3"].is_current
    assert not res["v1"].is_current


def test_lookup_delete_marker_and_hard_deleted_version(s3, bucket_factory, daemon_factory):
    bucket, bucket_id = bucket_factory("enabled")
    v1 = s3.put_object(Bucket=bucket, Key="deleted-marker-a", Body=b"content-v1")["VersionId"]
    del_out = s3.delete_object(Bucket=bucket, Key="deleted-marker-a")
    assert del_out.get("DeleteMarker") is True
    d1 = del_out["VersionId"]

    w1 = s3.put_object(Bucket=bucket, Key="hard-deleted-b", Body=b"content-w1")["VersionId"]
    w2 = s3.put_object(Bucket=bucket, Key="hard-deleted-b", Body=b"content-w2")["VersionId"]
    s3.delete_object(Bucket=bucket, Key="hard-deleted-b", VersionId=w1)

    _compare_point_and_list(
        daemon_factory,
        bucket,
        bucket_id,
        [
            ("dm", "deleted-marker-a", d1, "point_not_found", "NOT_FOUND"),
            ("v1", "deleted-marker-a", v1, "point", "DISCOVERED"),
            ("gone", "hard-deleted-b", w1, "fallback_absent", "NOT_FOUND"),
            ("w2", "hard-deleted-b", w2, "point", "DISCOVERED"),
        ],
    )


def test_lookup_suspended_bucket_current_null_and_old_version(s3, bucket_factory, daemon_factory):
    bucket, bucket_id = bucket_factory("enabled")
    v1 = s3.put_object(Bucket=bucket, Key="suspended-current-a", Body=b"content-v1")["VersionId"]
    s3.put_bucket_versioning(Bucket=bucket, VersioningConfiguration={"Status": "Suspended"})
    s3.put_object(Bucket=bucket, Key="suspended-current-a", Body=b"content-null")

    res = _compare_point_and_list(
        daemon_factory,
        bucket,
        bucket_id,
        [
            ("null", "suspended-current-a", None, "point", "DISCOVERED"),
            ("v1", "suspended-current-a", v1, "point", "DISCOVERED"),
        ],
    )
    assert res["null"].is_current


def test_lookup_suspended_bucket_null_delete_marker(s3, bucket_factory, daemon_factory):
    bucket, bucket_id = bucket_factory("suspended")
    s3.put_object(Bucket=bucket, Key="suspended-dm-a", Body=b"content-a")
    s3.delete_object(Bucket=bucket, Key="suspended-dm-a")

    _compare_point_and_list(
        daemon_factory,
        bucket,
        bucket_id,
        [("nulldm", "suspended-dm-a", None, "point_not_found", "NOT_FOUND")],
    )


def test_lookup_plain_to_versioned_null_current_and_noncurrent(
    s3, bucket_factory, daemon_factory
):
    bucket, bucket_id = bucket_factory("none")
    s3.put_object(Bucket=bucket, Key="promoted-a", Body=b"content-a")
    s3.put_object(Bucket=bucket, Key="promoted-b", Body=b"content-b")
    s3.put_bucket_versioning(Bucket=bucket, VersioningConfiguration={"Status": "Enabled"})
    u2 = s3.put_object(Bucket=bucket, Key="promoted-a", Body=b"content-a-u2")["VersionId"]

    res = _compare_point_and_list(
        daemon_factory,
        bucket,
        bucket_id,
        [
            ("anull", "promoted-a", None, "point", "DISCOVERED"),
            ("au2", "promoted-a", u2, "point", "DISCOVERED"),
            ("bnull", "promoted-b", None, "point", "DISCOVERED"),
        ],
    )
    assert res["anull"].present
    assert not res["anull"].is_current
    assert res["bnull"].is_current


def test_lookup_matches_after_bucket_reshard(cluster, s3, bucket_factory, daemon_factory):
    bucket, bucket_id = bucket_factory("none")
    for idx in range(20):
        s3.put_object(Bucket=bucket, Key=f"reshard-{idx:02d}", Body=f"content-{idx:02d}".encode())

    before_shards = int(cluster.bucket_stats(bucket)["num_shards"])
    target_shards = 13 if before_shards == 7 else 7
    cluster.bucket_reshard(bucket, target_shards)

    after_shards = int(cluster.bucket_stats(bucket)["num_shards"])
    assert after_shards == target_shards
    layout = cluster.bucket_layout(bucket)
    assert int(layout["layout"]["current_index"]["gen"]) >= 1

    variants = [(f"o{idx:02d}", f"reshard-{idx:02d}", None, "point", "DISCOVERED") for idx in range(20)]
    _compare_point_and_list(daemon_factory, bucket, bucket_id, variants)


def test_lookup_falls_back_for_pending_existing_key(
    s3, bucket_factory, daemon_factory, pending_tool_bin
):
    bucket, bucket_id = bucket_factory("none")
    key = "pending-existing"
    tag = f"pending-{uuid.uuid4().hex[:8]}"
    s3.put_object(Bucket=bucket, Key=key, Body=b"content-a")

    tool_daemon = daemon_factory(auto_start=False)
    try:
        def prepare() -> None:
            res = _run_pending_tool(
                pending_tool_bin, tool_daemon.config_path, bucket, bucket_id, key, tag, "prepare"
            )
            assert res.returncode == 0, res.stderr.decode(errors="replace")

        _compare_point_and_list(
            daemon_factory,
            bucket,
            bucket_id,
            [("a", key, None, "fallback_pending", "DISCOVERED")],
            before_point=prepare,
        )
    finally:
        cancel = _run_pending_tool(
            pending_tool_bin, tool_daemon.config_path, bucket, bucket_id, key, tag, "cancel"
        )
        assert cancel.returncode == 0, cancel.stderr.decode(errors="replace")


def test_lookup_falls_back_for_pending_missing_key(
    bucket_factory, daemon_factory, pending_tool_bin
):
    bucket, bucket_id = bucket_factory("none")
    key = "pending-missing"
    tag = f"pending-{uuid.uuid4().hex[:8]}"

    tool_daemon = daemon_factory(auto_start=False)
    try:
        def prepare() -> None:
            res = _run_pending_tool(
                pending_tool_bin, tool_daemon.config_path, bucket, bucket_id, key, tag, "prepare"
            )
            assert res.returncode == 0, res.stderr.decode(errors="replace")

        _compare_point_and_list(
            daemon_factory,
            bucket,
            bucket_id,
            [("new", key, None, "fallback_pending", "NOT_FOUND")],
            before_point=prepare,
        )
    finally:
        cancel = _run_pending_tool(
            pending_tool_bin, tool_daemon.config_path, bucket, bucket_id, key, tag, "cancel"
        )
        assert cancel.returncode == 0, cancel.stderr.decode(errors="replace")


def test_lookup_completed_multipart_with_open_upload(s3, bucket_factory, daemon_factory):
    bucket, bucket_id = bucket_factory("none")
    key = "multipart-with-open-upload"
    part_data = b"\x00" * (5 * 1024 * 1024)
    up_id = s3.create_multipart_upload(Bucket=bucket, Key=key)["UploadId"]
    parts = []
    for part_num in (1, 2):
        resp = s3.upload_part(
            Bucket=bucket, Key=key, UploadId=up_id, PartNumber=part_num, Body=part_data
        )
        parts.append({"PartNumber": part_num, "ETag": resp["ETag"]})
    s3.complete_multipart_upload(
        Bucket=bucket, Key=key, UploadId=up_id, MultipartUpload={"Parts": parts}
    )

    open_up_id = s3.create_multipart_upload(Bucket=bucket, Key=key)["UploadId"]
    try:
        res = _compare_point_and_list(
            daemon_factory,
            bucket,
            bucket_id,
            [("a", key, None, "point", "DISCOVERED")],
        )
        assert res["a"].size == 10 * 1024 * 1024
    finally:
        s3.abort_multipart_upload(Bucket=bucket, Key=key, UploadId=open_up_id)


def test_transition_decisions_and_phases_match_between_point_and_list(
    s3, bucket_factory, daemon_factory
):
    bp, bpid = bucket_factory("enabled")
    bl, blid = bucket_factory("enabled")

    v_a_p = s3.put_object(Bucket=bp, Key="parity-a", Body=b"content-a-p")["VersionId"]
    v_a_l = s3.put_object(Bucket=bl, Key="parity-a", Body=b"content-a-l")["VersionId"]

    x1_p = s3.put_object(Bucket=bp, Key="parity-v", Body=b"content-v1-p")["VersionId"]
    x2_p = s3.put_object(Bucket=bp, Key="parity-v", Body=b"content-v2-p")["VersionId"]
    x1_l = s3.put_object(Bucket=bl, Key="parity-v", Body=b"content-v1-l")["VersionId"]
    x2_l = s3.put_object(Bucket=bl, Key="parity-v", Body=b"content-v2-l")["VersionId"]

    def run_sequence(
        mode: str, bucket: str, bucket_id: str, va: str, x1: str, x2: str
    ) -> dict[str, tuple[Response, dict[str, Any]]]:
        daemon = daemon_factory(index_lookup=mode, log_discover=True)
        out: dict[str, tuple[Response, dict[str, Any]]] = {}
        try:
            r1 = daemon.client.transition(
                bucket=bucket,
                bucket_id=bucket_id,
                key="parity-a",
                version_id=va,
                target_class=COLD_CLASS,
                job_id=f"{mode}-t1",
            )
            out["t1"] = (r1, daemon.transition_event(r1.job_id))

            r2 = daemon.client.transition(
                bucket=bucket,
                bucket_id=bucket_id,
                key="parity-a",
                version_id=va,
                target_class=COLD_CLASS,
                job_id=f"{mode}-t2",
            )
            out["t2"] = (r2, daemon.transition_event(r2.job_id))

            r3 = daemon.client.transition(
                bucket=bucket,
                bucket_id=bucket_id,
                key="parity-v",
                version_id=x1,
                target_class=COLD_CLASS,
                job_id=f"{mode}-t3",
            )
            out["t3"] = (r3, daemon.transition_event(r3.job_id))

            disc = daemon.client.discover(
                bucket=bucket,
                bucket_id=bucket_id,
                key="parity-v",
                version_id=x2,
                job_id=f"{mode}-t4d",
            )
            assert disc.outcome == "DISCOVERED"
            assert disc.mtime_ns > 0

            r4 = daemon.client.transition(
                bucket=bucket,
                bucket_id=bucket_id,
                key="parity-v",
                version_id=x2,
                target_class=COLD_CLASS,
                expected_mtime_ns=disc.mtime_ns + 1,
                job_id=f"{mode}-t4",
            )
            out["t4"] = (r4, daemon.transition_event(r4.job_id))

            r5 = daemon.client.transition(
                bucket=bucket,
                bucket_id=bucket_id,
                key="parity-none",
                target_class=COLD_CLASS,
                job_id=f"{mode}-t5",
            )
            out["t5"] = (r5, daemon.transition_event(r5.job_id))
        finally:
            daemon.stop()
        return out

    point_out = run_sequence("point", bp, bpid, v_a_p, x1_p, x2_p)
    list_out = run_sequence("list", bl, blid, v_a_l, x1_l, x2_l)

    expected_outcomes = {
        "t1": "COMPLETED",
        "t2": "ALREADY_IN_TARGET",
        "t3": "COMPLETED",
        "t4": "STALE",
        "t5": "NOT_FOUND",
    }
    for step, exp_outcome in expected_outcomes.items():
        p_resp, p_ev = point_out[step]
        l_resp, l_ev = list_out[step]
        assert p_resp.outcome == exp_outcome
        assert l_resp.outcome == exp_outcome
        assert p_ev["decision"] == l_ev["decision"]
        exp_p_lookup = "fallback_absent" if step == "t5" else "point"
        assert p_ev["lookup"] == exp_p_lookup
        assert l_ev["lookup"] == "list"

    for out in (point_out, list_out):
        t1_ev = out["t1"][1]
        assert t1_ev["precheck_us"] > 0
        assert t1_ev["copy_us"] > 0
        t4_ev = out["t4"][1]
        assert t4_ev["copy_us"] == 0

    head_p = s3.head_object(Bucket=bp, Key="parity-a", VersionId=v_a_p)
    head_l = s3.head_object(Bucket=bl, Key="parity-a", VersionId=v_a_l)
    assert head_p.get("StorageClass") == COLD_CLASS
    assert head_l.get("StorageClass") == COLD_CLASS
    assert_s3_object(
        s3, bp, "parity-a", version_id=v_a_p, storage_class=COLD_CLASS, md5_hex=head_p["ETag"].strip('"')
    )
    assert_s3_object(
        s3, bl, "parity-a", version_id=v_a_l, storage_class=COLD_CLASS, md5_hex=head_l["ETag"].strip('"')
    )


def test_lookup_rejects_invalid_mode_and_defaults_to_point_without_discover_log(
    s3, bucket_factory, daemon_factory
):
    bogus = daemon_factory(auto_start=False, index_lookup="bogus")
    env = dict(os.environ)
    lib_dir = bogus.binary.parent.parent / "lib"
    if lib_dir.is_dir():
        existing = env.get("LD_LIBRARY_PATH", "")
        env["LD_LIBRARY_PATH"] = f"{lib_dir}:{existing}" if existing else str(lib_dir)
    proc = subprocess.run(
        [str(bogus.binary), "--config", str(bogus.config_path)],
        env=env,
        capture_output=True,
        timeout=30.0,
    )
    assert proc.returncode != 0
    assert 'invalid index_lookup: must be "point" or "list"' in proc.stderr.decode(errors="replace")

    bucket, bucket_id = bucket_factory("none")
    s3.put_object(Bucket=bucket, Key="default-mode-object", Body=b"default-mode-payload")

    daemon = daemon_factory()
    # Omit optional keys from config to confirm daemon defaults directly.
    daemon.stop()
    cfg = dict(daemon.config)
    cfg.pop("index_lookup", None)
    cfg.pop("log_discover", None)
    import json

    daemon.config_path.write_text(json.dumps(cfg, indent=2))
    daemon.start()
    daemon.client.discover(bucket=bucket, bucket_id=bucket_id, key="default-mode-object")
    daemon.client.discover(bucket=bucket, bucket_id=bucket_id, key="default-mode-object")
    daemon.stop()

    assert not any(ev.get("event") == "discover" for ev in daemon.events())
    final_metrics = daemon.metrics_events()[-1]
    assert final_metrics["lookup_point"] == 2
    assert final_metrics["lookup_list"] == 0


@pytest.mark.slow
def test_lookup_bulk_transitions_match_and_record_exact_lookup_metrics(
    s3, bucket_factory, daemon_factory
):
    count = 200
    rp, rpid = bucket_factory("none")
    rl, rlid = bucket_factory("none")
    payload = b"\x00" * 4096

    def put_pair(idx: int) -> None:
        key = f"bulk-{idx:03d}"
        s3.put_object(Bucket=rp, Key=key, Body=payload)
        s3.put_object(Bucket=rl, Key=key, Body=payload)

    with ThreadPoolExecutor(max_workers=16) as pool:
        list(pool.map(put_pair, range(count)))

    def run_bulk(mode: str, bucket: str, bucket_id: str) -> dict[str, Any]:
        daemon = daemon_factory(index_lookup=mode, worker_threads=2, metrics_interval_ms=1000)
        try:
            def run_one(idx: int) -> None:
                key = f"bulk-{idx:03d}"
                disc = daemon.client.discover(bucket=bucket, bucket_id=bucket_id, key=key)
                assert disc.outcome == "DISCOVERED"
                trans = daemon.client.transition(
                    bucket=bucket,
                    bucket_id=bucket_id,
                    key=key,
                    target_class=COLD_CLASS,
                    expected_mtime_ns=disc.mtime_ns,
                )
                assert trans.outcome == "COMPLETED"

            with ThreadPoolExecutor(max_workers=2) as pool:
                list(pool.map(run_one, range(count)))
        finally:
            daemon.stop()
        return daemon.metrics_events()[-1]

    p_metrics = run_bulk("point", rp, rpid)
    l_metrics = run_bulk("list", rl, rlid)

    total = count * 2
    assert p_metrics["outcome_completed"] == count
    assert p_metrics["lookup_point"] == total
    assert p_metrics["lookup_fallback_absent"] == 0
    assert p_metrics["lookup_fallback_pending"] == 0
    assert p_metrics["lookup_fallback_mismatch"] == 0
    assert p_metrics["lookup_fallback_error"] == 0

    assert l_metrics["outcome_completed"] == count
    assert l_metrics["lookup_list"] == total
    assert l_metrics["lookup_point"] == 0
