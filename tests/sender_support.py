# SPDX-License-Identifier: LGPL-2.1-or-later
"""Tracked buckets, sender installation and postrequest completion receipts."""

import json
import socket
import struct
import time
import uuid
from contextlib import contextmanager
from pathlib import Path

from binaries import ROOT, binary
from cluster import delete_bucket_completely
from daemon import wait_until

MAGIC = b"RGWA"
VERSION = 1
FLAGS = 0


def encode_access_event(
    *,
    tenant: str,
    bucket_instance: str,
    bucket_name: str,
    object_name: str,
    kind: str = "u",
    instance: str = "",
) -> bytes:
    def lp(s: str) -> bytes:
        raw = s.encode("utf-8")
        return struct.pack(">I", len(raw)) + raw

    payload = (
        lp(tenant)
        + lp(bucket_instance)
        + lp(bucket_name)
        + lp(object_name)
        + kind.encode("ascii")
        + lp(instance)
    )
    return MAGIC + bytes([VERSION, FLAGS, 0, 0]) + struct.pack(">I", len(payload)) + payload


def send_datagram(socket_path: Path, packet: bytes) -> None:
    sock = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
    try:
        sock.sendto(packet, str(socket_path))
    finally:
        sock.close()


TARGET = "intelligent-tiering"

RECEIPT = """
-- Beast may flush the HTTP response before the postrequest script runs.
-- A second socket lets the client wait for the sender without changing ingress counts.
local load = assert(package.loadlib(cfg.native_module_path, "luaopen_rgw_tiering_sender"))
load().record_access({
  Bucket = {PlacementRule = {Name = "intelligent-tiering"}, Id = "ack", Name = "ack"},
  Object = {Name = Request.TransactionId, Instance = ""},
  RGWOp = "put_obj", HTTP = {Method = "PUT"}, Response = {HTTPStatusCode = 200},
}, {socket_path = cfg.socket_path .. ".ack"})
"""


@contextmanager
def installed(env, directory, tenant="", *, receipt_client=None):
    module = binary("SENDER_MODULE", "sender", "rgw_tiering_sender.so")
    source = (ROOT / "sender/postrequest.lua").read_text()
    path = directory / "access.sock"
    script = directory / "adapter.lua"
    if receipt_client is not None:
        source += RECEIPT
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
        if receipt_client is not None:
            # A new install while RGW is still processing the delete can leave
            # the replacement bytecode cached without a watch on its object.
            with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as sock:
                address = path.with_name(path.name + ".ack")
                sock.bind(str(address))
                sock.settimeout(0.3)
                # RGW processes pending bytecode additions every five seconds.
                # A short-lived script may still be queued even when a request
                # already sees no script. Keep probing through a complete cycle.
                cycle_end = time.monotonic() + 5.5

                def unloaded():
                    receipt_client.list_buckets()
                    try:
                        sock.recv(4109)
                    except TimeoutError:
                        return time.monotonic() >= cycle_end
                    return False

                try:
                    wait_until(unloaded, timeout=15, description="postrequest unload")
                finally:
                    address.unlink(missing_ok=True)


@contextmanager
def bucket(env, client, tenant="", tracked=True, *, name=None):
    name = name or "events-" + uuid.uuid4().hex[:12]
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
def receipts(client, path):
    """Match Lua completion to one request at a time on this client only.

    A receipt confirms the sender returned, not that ingress accepted the event.
    Parallel requests must use exact counts via wait_count() instead of receipts.
    """
    address = path.with_name(path.name + ".ack")
    with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as sock:
        sock.bind(str(address))

        def completed(parsed, **kwargs):
            request_id = parsed["ResponseMetadata"]["RequestId"]
            expected = encode_access_event(
                tenant="", bucket_instance="ack", bucket_name="ack", object_name=request_id
            )
            deadline = time.monotonic() + 3
            while True:
                sock.settimeout(max(0, deadline - time.monotonic()))
                try:
                    if sock.recv(4109) == expected:
                        return
                except (TimeoutError, BlockingIOError) as exc:
                    raise AssertionError(f"missing postrequest receipt for {request_id}") from exc

        client.meta.events.register("after-call.s3", completed)
        try:
            yield
        finally:
            client.meta.events.unregister("after-call.s3", completed)
            address.unlink(missing_ok=True)
