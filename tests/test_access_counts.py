# SPDX-License-Identifier: LGPL-2.1-or-later
"""S3 requests as seen in durable ingress counters and schedule hints."""

import pytest
from botocore.exceptions import ClientError
from daemon import wait_until


def version_key(name, response):
    version = response["VersionId"]
    assert version and version != "null"
    return name.encode() + b"\xff" + version.encode()


def enable_versions(chain):
    chain.s3.put_bucket_versioning(
        Bucket=chain.bucket, VersioningConfiguration={"Status": "Enabled"}
    )


def check_hint(chain, key, first_day):
    wait_until(
        lambda: bool(chain.inspect(key)["schedule_days"]),
        timeout=5,
        interval=0.1,
        description="durable ingress hint",
    )
    view = chain.inspect(key)
    assert view["tot"] == 1
    assert any(first_day <= day <= view["today"] for day in view["schedule_days"])


def test_access_bootstraps_control_and_only_counts_range_read(chain):
    s3, name, pools = chain.s3, chain.bucket, chain.pools
    obj = {"Bucket": name, "Key": "report"}
    day = chain.today
    s3.put_object(**obj, Body=b"report")
    chain.wait_count(b"report", 1)
    check_hint(chain, b"report", day)
    oid = "." + chain.instance
    assert pools.list_objects(pools.control_pool) == [oid]
    assert pools.get_omap(pools.control_pool, oid)["bucket_name"] == name
    assert oid not in pools.list_objects(pools.state_pool)

    s3.head_object(**obj)
    assert s3.list_objects_v2(Bucket=name)["KeyCount"] == 1
    with pytest.raises(ClientError) as error:
        s3.get_object(Bucket=name, Key="missing")
    assert error.value.response["ResponseMetadata"]["HTTPStatusCode"] == 404
    part = s3.get_object(**obj, Range="bytes=0-0")
    assert part["ResponseMetadata"]["HTTPStatusCode"] == 206
    assert part["Body"].read() == b"r"
    chain.drain_ingress()
    assert chain.counter(b"report") == 2
    assert chain.counter(b"missing") is None


def test_copy_overwrite_accumulates_only_at_destination(chain):
    source = {"Bucket": chain.bucket, "Key": "source"}
    chain.s3.put_object(**source, Body=b"source")
    chain.wait_count(b"source", 1)
    for total in (1, 2):
        chain.s3.copy_object(Bucket=chain.bucket, Key="destination", CopySource=source)
        chain.drain_ingress()
        assert chain.counter(b"destination") == total
        assert chain.counter(b"source") == 1
        if total == 1:
            chain.ingress.start()


def test_multipart_only_completion_creates_counter_and_hint(chain):
    s3 = chain.s3
    obj = {"Bucket": chain.bucket, "Key": "parts"}
    upload = dict(**obj, UploadId=s3.create_multipart_upload(**obj)["UploadId"])
    parts = []
    for number, body in enumerate((b"a" * (5 * 1024**2), b"b"), 1):
        part = s3.upload_part(**upload, PartNumber=number, Body=body)
        parts.append({"PartNumber": number, "ETag": part["ETag"]})
    assert len(s3.list_parts(**upload)["Parts"]) == 2
    chain.drain_ingress()
    assert chain.counter(b"parts") is None
    chain.ingress.start()
    day = chain.today
    s3.complete_multipart_upload(**upload, MultipartUpload={"Parts": parts})
    chain.wait_count(b"parts", 1)
    check_hint(chain, b"parts", day)


def test_versions_keep_separate_copy_multipart_and_latest_read_counts(chain):
    enable_versions(chain)
    s3, name = chain.s3, chain.bucket
    source = {"Bucket": name, "Key": "source"}
    key = version_key("source", s3.put_object(**source, Body=b"content"))
    chain.wait_count(key, 1)
    dest = {"Bucket": name, "Key": "copy"}
    s3.copy_object(**dest, CopySource=source)
    copied = version_key("copy", s3.head_object(**dest))
    obj = {"Bucket": name, "Key": "parts"}
    upload = dict(**obj, UploadId=s3.create_multipart_upload(**obj)["UploadId"])
    part = s3.upload_part(**upload, PartNumber=1, Body=b"part")
    done = s3.complete_multipart_upload(
        **upload, MultipartUpload={"Parts": [{"PartNumber": 1, "ETag": part["ETag"]}]}
    )
    completed = version_key("parts", done)
    assert s3.head_object(**obj)["VersionId"] == done["VersionId"]
    chain.drain_ingress()
    for identity in (copied, completed):
        assert chain.counter(identity) == 1
    assert chain.counter(key) == 1
    chain.ingress.start()
    assert s3.get_object(**source)["Body"].read() == b"content"
    chain.drain_ingress()
    assert chain.counter(key) == 2
    assert chain.counter(copied) == chain.counter(completed) == 1
    for plain in (b"source", b"copy", b"parts"):
        assert chain.counter(plain) is None


def test_metadata_deletes_and_aborted_part_copy_preserve_totals(chain):
    s3, name = chain.s3, chain.bucket
    source = {"Bucket": name, "Key": "source"}
    for key in ("source", "other"):
        s3.put_object(Bucket=name, Key=key, Body=b"data")
        chain.wait_count(key.encode(), 1)
    s3.get_object_tagging(**source)
    s3.put_object_tagging(**source, Tagging={"TagSet": [{"Key": "t", "Value": "v"}]})
    s3.get_object_acl(**source)
    s3.list_object_versions(Bucket=name)
    obj = {"Bucket": name, "Key": "aborted"}
    upload = dict(**obj, UploadId=s3.create_multipart_upload(**obj)["UploadId"])
    s3.upload_part_copy(**upload, PartNumber=1, CopySource=source)
    s3.list_parts(**upload)
    s3.list_multipart_uploads(Bucket=name)
    s3.abort_multipart_upload(**upload)
    chain.drain_ingress()
    assert chain.counter(b"source") == 1
    assert chain.counter(b"aborted") is None
    chain.ingress.start()
    s3.delete_object(**source)
    s3.delete_objects(Bucket=name, Delete={"Objects": [{"Key": "other"}]})
    enable_versions(chain)
    source["Key"] = "versioned"
    version = version_key("versioned", s3.put_object(**source, Body=b"new"))
    chain.wait_count(version, 1)
    deleted = s3.delete_object(**source)
    assert deleted["DeleteMarker"]
    with pytest.raises(ClientError) as error:
        s3.get_object(**source)
    assert error.value.response["ResponseMetadata"]["HTTPStatusCode"] == 404
    chain.drain_ingress()
    assert chain.counter(b"aborted") is None
    for key in (b"source", b"other", version):
        assert chain.counter(key) == 1
    assert chain.counter(version_key("versioned", deleted)) is None
    assert chain.counter(b"versioned") is None


def test_failed_completion_copy_and_conditional_get_do_not_count(chain):
    s3, name = chain.s3, chain.bucket
    obj = {"Bucket": name, "Key": "parts"}
    upload = dict(**obj, UploadId=s3.create_multipart_upload(**obj)["UploadId"])
    s3.upload_part(**upload, PartNumber=1, Body=b"part")
    with pytest.raises(ClientError) as error:
        s3.complete_multipart_upload(
            **upload, MultipartUpload={"Parts": [{"PartNumber": 1, "ETag": "0" * 32}]}
        )
    assert error.value.response["Error"]["Code"] == "InvalidPart"
    s3.abort_multipart_upload(**upload)
    with pytest.raises(ClientError) as error:
        s3.copy_object(Bucket=name, Key="copy", CopySource={"Bucket": name, "Key": "absent"})
    assert error.value.response["ResponseMetadata"]["HTTPStatusCode"] == 404
    obj["Key"] = "unchanged"
    put = s3.put_object(**obj, Body=b"body")
    chain.wait_count(b"unchanged", 1)
    with pytest.raises(ClientError) as error:
        s3.get_object(**obj, IfNoneMatch=put["ETag"])
    assert error.value.response["ResponseMetadata"]["HTTPStatusCode"] == 304
    chain.drain_ingress()
    assert chain.counter(b"unchanged") == 1
    assert chain.counter(b"parts") is None
    assert chain.counter(b"copy") is None
