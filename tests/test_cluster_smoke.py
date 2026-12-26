# SPDX-License-Identifier: LGPL-2.1-or-later
"""Checks that the vstart cluster on this machine serves S3 before other tests rely on it."""

import uuid


def test_object_survives_put_and_get(s3):
    bucket = f"smoke-{uuid.uuid4().hex[:12]}"
    body = uuid.uuid4().bytes * 512
    s3.create_bucket(Bucket=bucket)

    s3.put_object(Bucket=bucket, Key="object", Body=body)

    assert s3.get_object(Bucket=bucket, Key="object")["Body"].read() == body
