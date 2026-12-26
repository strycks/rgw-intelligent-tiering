# SPDX-License-Identifier: LGPL-2.1-or-later
"""Run the transition CLI against vstart."""

import json
import subprocess

from binaries import binary
from cluster import COLD_CLASS, assert_s3_object, md5_bytes


def test_cli_moves_discovered_object(s3, bucket_factory, daemon_factory):
    daemon = daemon_factory()
    bucket, bucket_id = bucket_factory("none")
    key = "cli-object"
    body = b"transition via cli"
    s3.put_object(Bucket=bucket, Key=key, Body=body)
    cli = binary("TRANSITION_CLI_BIN", "core", "rgw-tier-transition-cli")

    def invoke(*args):
        output = subprocess.check_output(
            [
                cli, "--socket", daemon.socket_path, "--bucket", bucket,
                "--bucket-id", bucket_id, "--object", key, *args,
            ],
            timeout=60,
        )
        return json.loads(output)

    before = invoke("--op", "discover")
    assert before["outcome"] == "DISCOVERED"
    assert before["snapshot_present"] and before["id_tag_real"]
    assert before["storage_class"] == "STANDARD"
    after = invoke("--target", COLD_CLASS, "--expected-mtime-ns", before["mtime_ns"])
    assert after["outcome"] == "COMPLETED"
    assert after["mtime_ns"] == before["mtime_ns"]
    assert after["storage_class"] == COLD_CLASS
    assert_s3_object(s3, bucket, key, storage_class=COLD_CLASS, md5_hex=md5_bytes(body))
