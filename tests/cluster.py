# SPDX-License-Identifier: LGPL-2.1-or-later
"""Helpers for interacting with the local Ceph vstart cluster."""

from dataclasses import dataclass
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import re
import signal
import socket
import subprocess
from typing import Any
from urllib.parse import urlparse

from botocore.exceptions import ClientError

from daemon import wait_until

COLD_CLASS = "COLD"
COLD_POOL = "default.rgw.buckets.cold"
DEFAULT_PLACEMENT = "default-placement"


@dataclass(frozen=True)
class ClusterEnv:
    ceph_root: Path
    ceph_conf: Path
    keyring: Path
    bin_dir: Path
    lib_dir: Path
    s3_endpoint: str
    rgw_host: str
    rgw_port: int
    daemon_bin: Path
    testhooks_bin: Path
    pending_tool_bin: Path

    @classmethod
    def discover(cls) -> "ClusterEnv":
        ceph_build = Path(os.environ.get("CEPH_BUILD", "/ceph/build"))
        endpoint = os.environ.get("S3_ENDPOINT", "http://127.0.0.1:8000")
        parsed = urlparse(endpoint)
        host = parsed.hostname or "127.0.0.1"
        port = parsed.port or (443 if parsed.scheme == "https" else 80)
        bin_dir = ceph_build / "bin"
        return cls(
            ceph_root=ceph_build,
            ceph_conf=Path(os.environ.get("CEPH_CONF", str(ceph_build / "ceph.conf"))),
            keyring=Path(os.environ.get("CEPH_KEYRING", str(ceph_build / "keyring"))),
            bin_dir=bin_dir,
            lib_dir=ceph_build / "lib",
            s3_endpoint=endpoint,
            rgw_host=host,
            rgw_port=port,
            daemon_bin=Path(
                os.environ.get("TRANSITIOND_BIN", str(bin_dir / "rgw-tier-transitiond"))
            ),
            testhooks_bin=Path(
                os.environ.get(
                    "TRANSITIOND_TESTHOOKS_BIN", str(bin_dir / "rgw-tier-transitiond-testhooks")
                )
            ),
            pending_tool_bin=Path(
                os.environ.get(
                    "INDEX_PENDING_TOOL_BIN", str(bin_dir / "rgw-tier-index-pending-tool")
                )
            ),
        )

    def _env(self) -> dict[str, str]:
        env = dict(os.environ)
        existing = env.get("LD_LIBRARY_PATH", "")
        env["LD_LIBRARY_PATH"] = f"{self.lib_dir}:{existing}" if existing else str(self.lib_dir)
        return env

    def _run(self, tool: str, args: list[str], timeout: float = 45.0) -> subprocess.CompletedProcess[bytes]:
        cmd = [str(self.bin_dir / tool), *args]
        return subprocess.run(cmd, env=self._env(), capture_output=True, timeout=timeout)

    def cluster_skip_reason(self) -> str | None:
        """Return a skip reason only when the configured S3 endpoint is unreachable.

        Once the endpoint accepts TCP connections, broken config, keyring, or binaries are
        configuration errors and raise RuntimeError instead of skipping.
        """
        try:
            with socket.create_connection((self.rgw_host, self.rgw_port), timeout=1.0):
                pass
        except OSError as exc:
            return f"RGW endpoint {self.s3_endpoint} is not reachable ({exc})"

        if not self.ceph_conf.is_file():
            raise RuntimeError(
                f"RGW endpoint {self.s3_endpoint} is reachable, but Ceph config is missing at "
                f"{self.ceph_conf}"
            )
        if not self.keyring.is_file():
            raise RuntimeError(
                f"RGW endpoint {self.s3_endpoint} is reachable, but Ceph keyring is missing at "
                f"{self.keyring}"
            )
        for tool in ("ceph", "rados", "radosgw-admin"):
            if not (self.bin_dir / tool).is_file():
                raise RuntimeError(
                    f"RGW endpoint {self.s3_endpoint} is reachable, but Ceph binary is missing at "
                    f"{self.bin_dir / tool}"
                )
        res = self._run(
            "ceph",
            ["-c", str(self.ceph_conf), "-k", str(self.keyring), "--connect-timeout", "3", "health"],
            timeout=15.0,
        )
        if res.returncode != 0:
            raise RuntimeError(
                f"RGW endpoint {self.s3_endpoint} is reachable, but ceph health failed "
                f"(rc={res.returncode}): {res.stderr.decode(errors='replace').strip()}"
            )
        return None

    def ceph(self, *args: str, timeout: float = 45.0) -> str:
        res = self._run(
            "ceph",
            ["-c", str(self.ceph_conf), "-k", str(self.keyring), *args],
            timeout=timeout,
        )
        if res.returncode != 0:
            raise RuntimeError(
                f"ceph {' '.join(args)} failed (rc={res.returncode}): "
                f"{res.stderr.decode(errors='replace')}"
            )
        return res.stdout.decode(errors="replace")

    def admin_json(self, *args: str, timeout: float = 45.0) -> Any:
        res = self._run(
            "radosgw-admin",
            ["-c", str(self.ceph_conf), "-k", str(self.keyring), *args],
            timeout=timeout,
        )
        if res.returncode != 0:
            raise RuntimeError(
                f"radosgw-admin {' '.join(args)} failed (rc={res.returncode}): "
                f"{res.stderr.decode(errors='replace')}"
            )
        text = res.stdout.decode(errors="replace").strip()
        return json.loads(text) if text else {}

    def rados_ls(self, pool: str, timeout: float = 30.0) -> list[str]:
        res = self._run(
            "rados",
            ["-c", str(self.ceph_conf), "-k", str(self.keyring), "-p", pool, "ls"],
            timeout=timeout,
        )
        if res.returncode != 0:
            raise RuntimeError(
                f"rados -p {pool} ls failed (rc={res.returncode}): "
                f"{res.stderr.decode(errors='replace')}"
            )
        return [line for line in res.stdout.decode(errors="replace").splitlines() if line]

    def rados_stat(
        self, pool: str, oid: str, timeout: float = 30.0
    ) -> subprocess.CompletedProcess[bytes]:
        return self._run(
            "rados",
            ["-c", str(self.ceph_conf), "-k", str(self.keyring), "-p", pool, "stat", oid],
            timeout=timeout,
        )

    def rados_rm(self, pool: str, oid: str, timeout: float = 30.0) -> None:
        res = self._run(
            "rados",
            ["-c", str(self.ceph_conf), "-k", str(self.keyring), "-p", pool, "rm", oid],
            timeout=timeout,
        )
        if res.returncode != 0:
            raise RuntimeError(
                f"rados -p {pool} rm {oid} failed (rc={res.returncode}): "
                f"{res.stderr.decode(errors='replace')}"
            )

    def bucket_radoslist(self, bucket: str, timeout: float = 45.0) -> list[str]:
        res = self._run(
            "radosgw-admin",
            [
                "-c",
                str(self.ceph_conf),
                "-k",
                str(self.keyring),
                "bucket",
                "radoslist",
                "--bucket",
                bucket,
            ],
            timeout=timeout,
        )
        if res.returncode != 0:
            raise RuntimeError(
                f"radosgw-admin bucket radoslist --bucket {bucket} failed (rc={res.returncode}): "
                f"{res.stderr.decode(errors='replace')}"
            )
        return [line.strip() for line in res.stdout.decode(errors="replace").splitlines() if line.strip()]

    def zone_get(self) -> dict[str, Any]:
        return self.admin_json("zone", "get")

    def bucket_stats(self, bucket: str) -> dict[str, Any]:
        return self.admin_json("bucket", "stats", "--bucket", bucket)

    def bucket_layout(self, bucket: str) -> dict[str, Any]:
        return self.admin_json("bucket", "layout", "--bucket", bucket)

    def bucket_reshard(self, bucket: str, num_shards: int) -> None:
        res = self._run(
            "radosgw-admin",
            [
                "-c",
                str(self.ceph_conf),
                "-k",
                str(self.keyring),
                "bucket",
                "reshard",
                "--bucket",
                bucket,
                "--num-shards",
                str(num_shards),
                "--yes-i-really-mean-it",
            ],
            timeout=60.0,
        )
        if res.returncode != 0:
            raise RuntimeError(
                f"radosgw-admin bucket reshard --bucket {bucket} failed (rc={res.returncode}): "
                f"{res.stderr.decode(errors='replace')}"
            )

    def gc_process(self) -> None:
        """Run radosgw-admin gc process --include-all across the entire test cluster."""
        res = self._run(
            "radosgw-admin",
            [
                "-c",
                str(self.ceph_conf),
                "-k",
                str(self.keyring),
                "gc",
                "process",
                "--include-all",
            ],
            timeout=60.0,
        )
        if res.returncode != 0:
            raise RuntimeError(
                f"radosgw-admin gc process --include-all failed (rc={res.returncode}): "
                f"{res.stderr.decode(errors='replace')}"
            )

    def admin_daemon(self, asok: Path, *args: str, timeout: float = 15.0) -> Any:
        res = self._run("ceph", ["--admin-daemon", str(asok), *args], timeout=timeout)
        if res.returncode != 0:
            raise RuntimeError(
                f"ceph --admin-daemon {asok} {' '.join(args)} failed (rc={res.returncode}): "
                f"{res.stderr.decode(errors='replace')}"
            )
        text = res.stdout.decode(errors="replace").strip()
        return json.loads(text) if text else {}

    def proven_tail_set(
        self,
        bucket: str,
        key: str,
        *,
        layout: str,
        expected_parts: int = 0,
        part_size: int = 0,
        upload_id: str = "",
        storage_class: str = "STANDARD",
    ) -> tuple[str, str, list[str]]:
        """Return (pool, manifest_prefix, tail_oids) after validating the RADOS object layout.

        Verifies the exact expected stripe count and confirms every tail OID exists in the
        resolved pool via rados stat.
        """
        import math

        stat = self.object_stat(bucket, key)
        obj_size = int(stat.get("accounted_size", stat["size"]))
        manifest = stat["manifest"]
        head_size = int(manifest["head_size"])
        rules = manifest.get("rules", [])
        if rules:
            stripe_size = int(rules[0]["val"]["stripe_max_size"])
        else:
            stripe_size = int(manifest["stripe_max_size"])
        prefix = str(manifest["prefix"])
        tail_placement = manifest.get("tail_placement", {})
        tail_marker = str(
            tail_placement.get("bucket", {}).get("marker")
            or manifest.get("tail_bucket", {}).get("marker")
            or tail_placement["bucket_marker"]
        )
        prule = str(tail_placement.get("placement_rule") or DEFAULT_PLACEMENT).split("/", 1)[0]

        zone = self.zone_get()
        pool = ""
        for entry in zone.get("placement_pools", []):
            if entry.get("key") == prule:
                sc_map = entry.get("val", {}).get("storage_classes", {})
                pool = str(
                    sc_map.get(storage_class, {}).get("data_pool")
                    or entry.get("val", {}).get("data_pool")
                    or ""
                )
                break
        if not pool:
            raise RuntimeError(
                f"could not resolve tail pool for rule {prule!r} class {storage_class!r}"
            )

        if layout == "multipart":
            expected_prefix = f"{key}.{upload_id}"
            if prefix != expected_prefix or head_size != 0:
                raise AssertionError(
                    f"unexpected multipart manifest: prefix={prefix!r} (expected {expected_prefix!r}), "
                    f"head_size={head_size}"
                )

        head_oid = f"{tail_marker}_{key}"
        tail_oids: list[str] = []
        for oid in self.bucket_radoslist(bucket):
            if oid == head_oid:
                continue
            if layout == "atomic":
                shadow_pfx = f"{tail_marker}__shadow_{prefix}"
                if oid.startswith(shadow_pfx) and re.fullmatch(
                    r"0|[1-9][0-9]*", oid[len(shadow_pfx) :]
                ):
                    tail_oids.append(oid)
                else:
                    raise AssertionError(f"unexpected atomic oid {oid!r} (prefix {shadow_pfx!r})")
            elif layout == "multipart":
                mp_base = f"{tail_marker}__multipart_{prefix}."
                sh_base = f"{tail_marker}__shadow_{prefix}."
                if oid.startswith(mp_base):
                    suffix = oid[len(mp_base) :]
                    if re.fullmatch(r"[1-9][0-9]*", suffix) and 1 <= int(suffix) <= expected_parts:
                        tail_oids.append(oid)
                        continue
                elif oid.startswith(sh_base):
                    rest = oid[len(sh_base) :]
                    match = re.fullmatch(r"([1-9][0-9]*)_([1-9][0-9]*)", rest)
                    if match and 1 <= int(match.group(1)) <= expected_parts:
                        tail_oids.append(oid)
                        continue
                raise AssertionError(f"unexpected multipart oid {oid!r} for prefix {prefix!r}")
            else:
                raise ValueError(f"unknown layout {layout!r}")

        if layout == "atomic":
            expected_count = math.ceil((obj_size - head_size) / float(stripe_size))
            if len(tail_oids) != expected_count or expected_count <= 0:
                raise AssertionError(
                    f"atomic tail count {len(tail_oids)} != expected {expected_count}"
                )
        else:
            if expected_parts <= 0 or part_size <= 0:
                raise ValueError("multipart tail proof requires positive expected_parts and part_size")
            expected_count = expected_parts * math.ceil(part_size / float(stripe_size))
            if len(tail_oids) != expected_count or expected_count <= 0:
                raise AssertionError(
                    f"multipart tail count {len(tail_oids)} != expected {expected_count}"
                )

        for oid in tail_oids:
            res = self.rados_stat(pool, oid)
            if res.returncode != 0:
                raise AssertionError(
                    f"rados stat failed for tail oid {oid!r} in pool {pool!r} "
                    f"(rc={res.returncode}): {res.stderr.decode(errors='replace').strip()}"
                )

        return pool, prefix, sorted(tail_oids)

    def object_stat(self, bucket: str, key: str, version_id: str | None = None) -> dict[str, Any]:
        args = ["object", "stat", "--bucket", bucket, "--object", key]
        if version_id is not None and version_id != "":
            args.extend(["--object-version", version_id])
        return self.admin_json(*args)

    def cold_pool_objects_for_marker(self, marker: str) -> list[str]:
        prefix = f"{marker}_"
        return sorted(name for name in self.rados_ls(COLD_POOL) if prefix in name)

    def _restart_rgw(self) -> None:
        pid_file = self.ceph_root / "out" / f"radosgw.{self.rgw_port}.pid"
        if not pid_file.is_file():
            raise RuntimeError(f"RGW pid file not found at {pid_file}")
        old_pid = int(pid_file.read_text().strip())
        cmdline_raw = Path(f"/proc/{old_pid}/cmdline").read_bytes()
        argv = [arg.decode() for arg in cmdline_raw.split(b"\0") if arg]
        os.kill(old_pid, signal.SIGTERM)
        wait_until(
            lambda: not Path(f"/proc/{old_pid}").exists(),
            timeout=30.0,
            description=f"RGW pid {old_pid} exit",
        )
        pid_file.unlink(missing_ok=True)
        subprocess.run(argv, env=self._env(), check=True, timeout=30.0)

        def rgw_listening() -> bool:
            try:
                with socket.create_connection((self.rgw_host, self.rgw_port), timeout=0.2):
                    return True
            except OSError:
                return False

        wait_until(rgw_listening, timeout=30.0, description="RGW restart")

    def ensure_cold_storage_class(self) -> None:
        """Ensure default.rgw.buckets.cold and placement class COLD exist, restarting RGW if added."""
        changed = False
        pools = set(self.ceph("osd", "pool", "ls").splitlines())
        if COLD_POOL not in pools:
            self.ceph("osd", "pool", "create", COLD_POOL, "8", "8")
            self.ceph("osd", "pool", "application", "enable", COLD_POOL, "rgw")
            changed = True
        else:
            apps = json.loads(
                self.ceph("osd", "pool", "application", "get", COLD_POOL, "-f", "json")
            )
            if "rgw" not in apps:
                self.ceph("osd", "pool", "application", "enable", COLD_POOL, "rgw")
                changed = True

        zg = self.admin_json("zonegroup", "get", "--rgw-zonegroup=default")
        zg_classes: list[str] = []
        for target in zg.get("placement_targets", []):
            if target.get("name") == DEFAULT_PLACEMENT:
                zg_classes = target.get("storage_classes", [])
                break
        if COLD_CLASS not in zg_classes:
            self.admin_json(
                "zonegroup",
                "placement",
                "add",
                "--rgw-zonegroup=default",
                f"--placement-id={DEFAULT_PLACEMENT}",
                f"--storage-class={COLD_CLASS}",
            )
            changed = True

        zone = self.admin_json("zone", "get", "--rgw-zone=default")
        zone_classes: dict[str, Any] = {}
        for pool_entry in zone.get("placement_pools", []):
            if pool_entry.get("key") == DEFAULT_PLACEMENT:
                zone_classes = pool_entry.get("val", {}).get("storage_classes", {})
                break
        cold_entry = zone_classes.get(COLD_CLASS, {})
        if cold_entry.get("data_pool") != COLD_POOL:
            self.admin_json(
                "zone",
                "placement",
                "add",
                "--rgw-zone=default",
                f"--placement-id={DEFAULT_PLACEMENT}",
                f"--storage-class={COLD_CLASS}",
                f"--data-pool={COLD_POOL}",
            )
            changed = True

        if changed:
            self._restart_rgw()


def upload_multipart(
    s3: Any,
    bucket: str,
    key: str,
    *,
    part_count: int = 3,
    part_size: int = 5 * 1024 * 1024,
) -> tuple[str, int, str]:
    """Upload a multipart object whose data resides solely in tail objects."""
    upload_id = s3.create_multipart_upload(Bucket=bucket, Key=key)["UploadId"]
    parts: list[dict[str, Any]] = []
    digest = hashlib.md5(usedforsecurity=False)
    total = 0
    try:
        for part_num in range(1, part_count + 1):
            payload = os.urandom(part_size)
            digest.update(payload)
            total += len(payload)
            resp = s3.upload_part(
                Bucket=bucket,
                Key=key,
                PartNumber=part_num,
                UploadId=upload_id,
                Body=payload,
            )
            parts.append({"PartNumber": part_num, "ETag": resp["ETag"]})
        s3.complete_multipart_upload(
            Bucket=bucket,
            Key=key,
            UploadId=upload_id,
            MultipartUpload={"Parts": parts},
        )
    except Exception:
        try:
            s3.abort_multipart_upload(Bucket=bucket, Key=key, UploadId=upload_id)
        except ClientError:
            pass
        raise
    return upload_id, total, digest.hexdigest()


def md5_bytes(data: bytes) -> str:
    return hashlib.md5(data, usedforsecurity=False).hexdigest()


def assert_s3_object(
    s3: Any,
    bucket: str,
    key: str,
    *,
    storage_class: str,
    md5_hex: str,
    version_id: str | None = None,
) -> None:
    kwargs: dict[str, Any] = {"Bucket": bucket, "Key": key}
    if version_id is not None:
        kwargs["VersionId"] = version_id
    resp = s3.get_object(**kwargs)
    body = resp["Body"].read()
    actual_class = resp.get("StorageClass") or "STANDARD"
    actual_md5 = md5_bytes(body)
    assert actual_class == storage_class, f"expected class {storage_class}, got {actual_class}"
    assert actual_md5 == md5_hex, f"expected md5 {md5_hex}, got {actual_md5}"


def assert_s3_absent(s3: Any, bucket: str, key: str, *, version_id: str | None = None) -> None:
    kwargs: dict[str, Any] = {"Bucket": bucket, "Key": key}
    if version_id is not None:
        kwargs["VersionId"] = version_id
    try:
        s3.head_object(**kwargs)
    except ClientError as exc:
        code = exc.response.get("Error", {}).get("Code", "")
        assert code in {"404", "NoSuchKey", "NoSuchVersion", "NotFound"}, f"unexpected error: {exc}"
        return
    raise AssertionError(f"expected object {bucket}/{key} (version={version_id}) to be absent")


def latest_version_state(s3: Any, bucket: str, key: str) -> str:
    """Return the latest VersionId for key, 'delete-marker', or 'absent'."""
    resp = s3.list_object_versions(Bucket=bucket, Prefix=key)
    for marker in resp.get("DeleteMarkers", []):
        if marker["Key"] == key and marker.get("IsLatest"):
            return "delete-marker"
    for ver in resp.get("Versions", []):
        if ver["Key"] == key and ver.get("IsLatest"):
            return ver["VersionId"]
    return "absent"


def parse_ceph_mtime_ns(mtime_str: str) -> int:
    """Parse a Ceph ISO-8601 mtime string with up to nanosecond precision."""
    match = re.fullmatch(
        r"(\d{4}-\d{2}-\d{2})T(\d{2}:\d{2}:\d{2})(?:\.(\d+))?(Z|[+-]\d{2}:?\d{2})?",
        mtime_str.strip(),
    )
    if not match:
        raise ValueError(f"unrecognized Ceph mtime format: {mtime_str!r}")
    date_part, time_part, frac, tz_part = match.groups()
    if tz_part in (None, "Z"):
        tz_norm = "+00:00"
    elif ":" in tz_part:
        tz_norm = tz_part
    else:
        tz_norm = f"{tz_part[:3]}:{tz_part[3:]}"
    dt = datetime.fromisoformat(f"{date_part}T{time_part}{tz_norm}").astimezone(timezone.utc)
    ns_frac = int((frac or "").ljust(9, "0")[:9])
    return int(dt.timestamp()) * 1_000_000_000 + ns_frac


def delete_bucket_completely(s3: Any, bucket: str, *, max_rounds: int = 20) -> None:
    """Delete all multipart uploads, versions, delete markers, and the bucket itself.

    Raises RuntimeError if any deletion fails or the bucket cannot be emptied within max_rounds.
    """
    errors: list[str] = []

    def _error_code(exc: ClientError) -> str:
        return exc.response.get("Error", {}).get("Code", "")

    for _round in range(max_rounds):
        try:
            resp = s3.list_multipart_uploads(Bucket=bucket)
        except ClientError as exc:
            if _error_code(exc) == "NoSuchBucket":
                return
            errors.append(f"list_multipart_uploads({bucket}): {exc}")
            break
        uploads = resp.get("Uploads", [])
        if not uploads:
            break
        for upload in uploads:
            try:
                s3.abort_multipart_upload(
                    Bucket=bucket, Key=upload["Key"], UploadId=upload["UploadId"]
                )
            except ClientError as exc:
                if _error_code(exc) not in {"NoSuchUpload", "NoSuchBucket"}:
                    errors.append(
                        f"abort_multipart_upload({bucket}/{upload['Key']}, {upload['UploadId']}): "
                        f"{exc}"
                    )
        if errors:
            break
    else:
        errors.append(f"list_multipart_uploads({bucket}): exceeded {max_rounds} rounds")

    for _round in range(max_rounds):
        try:
            resp = s3.list_object_versions(Bucket=bucket)
        except ClientError as exc:
            if _error_code(exc) == "NoSuchBucket":
                return
            errors.append(f"list_object_versions({bucket}): {exc}")
            break
        entries = [
            {"Key": item["Key"], "VersionId": item["VersionId"]}
            for item in resp.get("Versions", []) + resp.get("DeleteMarkers", [])
        ]
        if not entries:
            break
        try:
            del_resp = s3.delete_objects(
                Bucket=bucket, Delete={"Objects": entries, "Quiet": True}
            )
        except ClientError as exc:
            errors.append(f"delete_objects({bucket}): {exc}")
            break
        del_errors = del_resp.get("Errors", [])
        if del_errors:
            for item in del_errors:
                errors.append(
                    f"delete_objects({bucket}/{item.get('Key')}, "
                    f"version={item.get('VersionId')}): "
                    f"{item.get('Code')}: {item.get('Message')}"
                )
            break
    else:
        errors.append(f"list_object_versions({bucket}): exceeded {max_rounds} rounds")

    try:
        s3.delete_bucket(Bucket=bucket)
    except ClientError as exc:
        if _error_code(exc) != "NoSuchBucket":
            errors.append(f"delete_bucket({bucket}): {exc}")

    if errors:
        raise RuntimeError(f"failed to clean up bucket {bucket}: " + "; ".join(errors))
