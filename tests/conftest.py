# SPDX-License-Identifier: LGPL-2.1-or-later
"""Fixtures shared by the cluster tests."""

import os

import boto3
import pytest
from botocore.config import Config


@pytest.fixture(scope="session")
def s3():
    """S3 client for the test user that vstart creates in every cluster."""
    # Fixed, public values from Ceph's vstart.sh; they open nothing but throwaway clusters.
    access_key = "0555b35654ad1656d804"
    secret_key = "h7GhxuBLTrlhVUyxSPUKUV8r/2EI4ngqJxD7iBdBYLhwluN30JaT3Q=="  # gitleaks:allow
    return boto3.client(
        "s3",
        endpoint_url=os.environ.get("S3_ENDPOINT", "http://127.0.0.1:8000"),
        aws_access_key_id=access_key,
        aws_secret_access_key=secret_key,
        region_name="us-east-1",
        config=Config(s3={"addressing_style": "path"}, retries={"max_attempts": 1}),
    )
