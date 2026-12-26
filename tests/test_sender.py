# SPDX-License-Identifier: LGPL-2.1-or-later
"""Postrequest tests for a disposable vstart cluster shared with the local RGW process."""

from contextlib import contextmanager
import json
import os
from pathlib import Path
import socket
import time
import uuid

import boto3
from botocore.exceptions import ClientError
import pytest
import requests

from cluster import ClusterEnv, delete_bucket_completely
from daemon import wait_until
from test_ingress import (
    BOOTSTRAP_NUM_SHARDS,
    IngressProc,
    djb32,
    encode_access_event,
    ingress_bin,
    ingress_pools,
)

ROOT = Path(__file__).resolve().parents[1]
TARGET = "intelligent-tiering"


@pytest.fixture(scope="module")
def env():
    cluster = ClusterEnv.discover()
    reason = cluster.cluster_skip_reason()
    if reason:
        pytest.skip(reason)
    return cluster


@contextmanager
def installed(env, directory, tenant=""):
    module = Path(os.getenv("SENDER_MODULE", ROOT / "build-debug/sender/rgw_tiering_sender.so"))
    source = (ROOT / "sender/postrequest.lua").read_text()
    path = directory / "access.sock"
    script = directory / "adapter.lua"
    script.write_text(
        source.replace(
            '"/opt/rgw-tiering/rgw_tiering_sender.so"', json.dumps(str(module.resolve(strict=True)))
        ).replace('"/run/rgw-tiering/access.sock"', json.dumps(str(path)))
    )

    def admin(action, *args):
        cmd = [
            "-c",
            str(env.ceph_conf),
            "-k",
            str(env.keyring),
            "script",
            action,
            "--context",
            "postrequest",
            *args,
        ]
        if tenant:
            cmd.extend(["--tenant", tenant, "--uid", "sender"])
        result = env._run("radosgw-admin", cmd)
        assert result.returncode == 0, result.stderr
        return result.stdout

    def absent():
        assert admin("get").startswith(b"no script exists for context: postrequest")

    absent()
    admin("put", "--infile", str(script))
    try:
        yield path
    finally:
        path.unlink(missing_ok=True)
        admin("rm")
        absent()


# Keep the script stable across requests while RGW watches the script object.
@pytest.fixture(scope="module")
def adapter(env, tmp_path_factory):
    with installed(env, tmp_path_factory.mktemp("sender")) as path:
        yield path


@pytest.fixture
def receiver_path(adapter):
    try:
        yield adapter
    finally:
        adapter.unlink(missing_ok=True)


@contextmanager
def bucket(env, client, tenant="", tracked=True):
    name = "events-" + uuid.uuid4().hex[:12]
    config = {}
    if tracked:
        region = env.admin_json("zonegroup", "get")["api_name"]
        config["CreateBucketConfiguration"] = {"LocationConstraint": f"{region}:{TARGET}"}
    client.create_bucket(Bucket=name, **config)
    try:
        args = ["--tenant", tenant, "--uid", "sender"] if tenant else []
        stats = env.admin_json("bucket", "stats", "--bucket", name, *args)
        assert (stats["placement_rule"] == TARGET) == tracked
        yield name, stats["id"]
    finally:
        delete_bucket_completely(client, name)


@contextmanager
def capture(env, path, client, tenant=""):
    with bucket(env, client, tenant) as (name, bid):
        with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as sock:
            sock.bind(str(path))

            def expect(key=None, version=None):
                if key is not None:
                    instance = "" if version in (None, "null") else version
                    packet = encode_access_event(
                        tenant=tenant,
                        bucket_instance=bid,
                        bucket_name=name,
                        object_name=key,
                        kind="v" if instance else "u",
                        instance=instance,
                    )
                    sock.settimeout(2)
                    assert sock.recv(4109) == packet
                sock.settimeout(0.1)
                with pytest.raises(socket.timeout):
                    sock.recv(4109)

            yield name, expect


@pytest.mark.parametrize("mode", ["none", "Enabled", "Suspended"])
def test_served_and_written_versions(env, s3, receiver_path, mode):
    with capture(env, receiver_path, s3) as (name, expect):
        if mode != "none":
            s3.put_bucket_versioning(Bucket=name, VersioningConfiguration={"Status": "Enabled"})
        if mode == "Suspended":
            s3.put_bucket_versioning(Bucket=name, VersioningConfiguration={"Status": mode})
        key = "đ" * 512
        obj = dict(Bucket=name, Key=key)
        put = s3.put_object(**obj, Body=b"abc")
        version = put.get("VersionId")
        assert bool(version and version != "null") == (mode == "Enabled")
        expect(key, version)
        assert s3.get_object(**obj)["Body"].read() == b"abc"
        expect(key, version)
        assert s3.get_object(**obj, Range="bytes=1-1")["Body"].read() == b"b"
        expect(key, version)
        if mode == "Enabled":
            latest = s3.put_object(**obj, Body=b"new")["VersionId"]
            expect(key, latest)
            assert s3.get_object(**obj, VersionId=version)["Body"].read() == b"abc"
            expect(key, version)
        s3.copy_object(Bucket=name, Key="destination", CopySource=obj)
        destination = s3.list_object_versions(Bucket=name, Prefix="destination")["Versions"][0]
        expect("destination", destination["VersionId"])

        part = dict(Bucket=name, Key="multipart")
        part["UploadId"] = s3.create_multipart_upload(**part)["UploadId"]
        expect()
        s3.upload_part(**part, PartNumber=1, Body=b"part")
        expect()
        etag = s3.upload_part_copy(**part, PartNumber=1, CopySource=obj)["CopyPartResult"]["ETag"]
        expect()
        s3.list_parts(**part)
        expect()
        done = s3.complete_multipart_upload(
            **part, MultipartUpload={"Parts": [{"PartNumber": 1, "ETag": etag}]}
        )
        expect("multipart", done.get("VersionId"))


def test_cold_object_is_counted(env, s3, receiver_path):
    with capture(env, receiver_path, s3) as (name, expect):
        obj = dict(Bucket=name, Key="cold")
        s3.put_object(**obj, Body=b"cold data", StorageClass="COLD")
        expect("cold")
        assert s3.head_object(**obj)["StorageClass"] == "COLD"
        expect()
        assert s3.get_object(**obj)["Body"].read() == b"cold data"
        expect("cold")


def test_excluded_operations(env, s3, receiver_path):
    with capture(env, receiver_path, s3) as (name, expect):
        obj = dict(Bucket=name, Key="source")
        put = s3.put_object(**obj, Body=b"a,b\n")
        expect("source")
        s3.head_object(**obj)
        expect()
        for kwargs, status in [
            ({"Key": "absent"}, 404),
            ({"Key": "source", "IfNoneMatch": put["ETag"]}, 304),
        ]:
            with pytest.raises(ClientError) as err:
                s3.get_object(Bucket=name, **kwargs)
            assert err.value.response["ResponseMetadata"]["HTTPStatusCode"] == status
            expect()
        with pytest.raises(ClientError) as err:
            s3.copy_object(**obj, CopySource={"Bucket": name, "Key": "missing"})
        assert err.value.response["ResponseMetadata"]["HTTPStatusCode"] == 404
        expect()
        response = s3.select_object_content(
            **obj,
            Expression="SELECT * FROM S3Object",
            ExpressionType="SQL",
            InputSerialization={"CSV": {}},
            OutputSerialization={"CSV": {}},
        )
        assert any("End" in event for event in response["Payload"])
        expect()
        s3.put_object_tagging(**obj, Tagging={"TagSet": [{"Key": "t", "Value": "v"}]})
        expect()
        s3.get_object_tagging(**obj)
        expect()
        s3.get_object_acl(**obj)
        expect()
        upload = s3.create_multipart_upload(**obj)["UploadId"]
        expect()
        with pytest.raises(ClientError) as err:
            s3.complete_multipart_upload(
                **obj,
                UploadId=upload,
                MultipartUpload={
                    "Parts": [{"PartNumber": 1, "ETag": "00000000000000000000000000000000"}]
                },
            )
        assert err.value.response["ResponseMetadata"]["HTTPStatusCode"] == 400
        expect()
        s3.abort_multipart_upload(**obj, UploadId=upload)
        expect()
        for headers in ({}, {"x-amz-copy-source": f"/{name}/source"}):
            denied = requests.put(f"{env.s3_endpoint}/{name}/denied", headers=headers, timeout=5)
            assert denied.status_code == 403
            expect()
        for status in (200, 201, 204):
            form = s3.generate_presigned_post(
                name,
                "form",
                Fields={"success_action_status": str(status)},
                Conditions=[{"success_action_status": str(status)}],
            )
            response = requests.post(
                form["url"], data=form["fields"], files={"file": ("file", b"body")}, timeout=5
            )
            assert response.status_code == status, response.text
            expect()
        s3.delete_object(**obj)
        expect()
        s3.delete_objects(Bucket=name, Delete={"Objects": [{"Key": "form"}]})
        expect()
        with bucket(env, s3, tracked=False) as (other, _):
            s3.put_object(Bucket=other, Key="plain", Body=b"x")
            s3.get_object(Bucket=other, Key="plain")["Body"].read()
            expect()


def test_tenant_identity(env, s3, tmp_path):
    tenant = "tenant" + uuid.uuid4().hex[:10]
    args = ["--tenant", tenant, "--uid", "sender"]
    user = env.admin_json("user", "create", *args, "--display-name", "Sender")
    try:
        key = user["keys"][0]
        client = boto3.client(
            "s3",
            endpoint_url=env.s3_endpoint,
            config=s3.meta.config,
            aws_access_key_id=key["access_key"],
            aws_secret_access_key=key["secret_key"],
        )
        with installed(env, tmp_path, tenant) as path, capture(env, path, client, tenant) as (
            name,
            expect,
        ):
            client.put_object(Bucket=name, Key="tenant-key", Body=b"x")
            expect("tenant-key")
    finally:
        env.admin_json("user", "rm", *args)


def test_unavailable_receiver(env, s3, receiver_path):
    path = receiver_path
    with bucket(env, s3) as (name, _):

        def timed(label):
            start = time.monotonic()
            s3.put_object(Bucket=name, Key=label, Body=b"x")
            assert s3.get_object(Bucket=name, Key=label)["Body"].read() == b"x"
            elapsed = time.monotonic() - start
            print(f"{label} PUT + GET {elapsed:.3f}s")
            assert elapsed < (1 if label == "unread" else 0.250)

        timed("missing")
        with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as sock:
            sock.bind(str(path))
            timed("unread")
            with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as writer:
                writer.setblocking(False)
                with pytest.raises(BlockingIOError):
                    for _ in range(int(Path("/proc/sys/net/unix/max_dgram_qlen").read_text()) + 2):
                        writer.sendto(b"x", str(path))
            timed("full")
            sock.settimeout(1)
            for _ in range(2):
                assert sock.recv(4109).startswith(b"RGWA")
            assert sock.recv(4109) == b"x"


def test_ingress_counter(env, s3, receiver_path, ingress_bin, ingress_pools):
    with bucket(env, s3) as (name, bid):
        proc = IngressProc(ingress_bin, ingress_pools, receiver_path.parent)
        try:
            proc.start()
            s3.put_object(Bucket=name, Key="counted", Body=b"x")
            oid = f".{bid}.0.7.{djb32(b'counted') % BOOTSTRAP_NUM_SHARDS}"
            wait_until(
                lambda: ingress_pools.get_omap(ingress_pools.counter_pool, oid) == {"counted": "1"},
                timeout=15,
                description="sender counter",
            )
            assert proc.stop() == 0, proc.stderr_text()
        finally:
            proc.cleanup()
