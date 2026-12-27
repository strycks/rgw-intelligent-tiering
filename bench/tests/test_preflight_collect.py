# SPDX-License-Identifier: LGPL-2.1-or-later
"""Tests for preflight and collect across agent (sharded) and lifecycle modes."""

from __future__ import annotations

import http.server
import io
import json
import threading
from collections.abc import Iterator
from contextlib import contextmanager
from datetime import UTC, datetime
from pathlib import Path
from typing import Any

import pytest

from rgw_tiering_bench.cli import run_cli
from rgw_tiering_bench.collect import CollectError, run_collect
from rgw_tiering_bench.config import (
    Config,
    HostConfig,
    LifecycleConfig,
    LifecycleTransition,
    SSHConfig,
)
from rgw_tiering_bench.preflight import (
    PreflightError,
    build_host_cmd,
    check_bucket_placement_and_empty,
    check_ceph_versions,
    check_warp_version,
    execute_preflight,
)
from rgw_tiering_bench.runner import RunResult


class _FakeChecker:
    def __init__(
        self,
        *,
        empty: bool = True,
        lc: LifecycleConfig | None = None,
        lc_present: bool = False,
    ) -> None:
        self._empty = empty
        self._lc = lc
        self._lc_present = lc_present

    def is_bucket_empty(self, bucket: str) -> bool:
        del bucket
        return self._empty

    def get_bucket_lifecycle(self, bucket: str) -> tuple[LifecycleConfig | None, bool]:
        del bucket
        return self._lc, self._lc_present


class _FakeRunner:
    def __init__(self, handler: Any) -> None:
        self._handler = handler
        self.calls: list[tuple[str, list[str]]] = []
        self._seq = 0

    def run(self, name: str, argv: list[str], opts: Any = None) -> RunResult:
        del opts
        self.calls.append((name, list(argv)))
        self._seq += 1
        code, stdout, stderr = self._handler(name, argv)
        if code != 0:
            res = RunResult(
                seq=self._seq,
                transcript_file=f"commands/{self._seq:04d}-{name}.json",
                exit_code=code,
                stdout=stdout,
                stderr=stderr,
            )
            from rgw_tiering_bench.runner import CommandError

            raise CommandError(f"{name} exited {code}", res)
        return RunResult(
            seq=self._seq,
            transcript_file=f"commands/{self._seq:04d}-{name}.json",
            exit_code=code,
            stdout=stdout,
            stderr=stderr,
        )


@contextmanager
def _fake_prom_server() -> Iterator[str]:
    class _H(http.server.BaseHTTPRequestHandler):
        def do_GET(self) -> None:
            if self.path == "/api/v1/status/buildinfo":
                body = b'{"status":"success","data":{"version":"2.50.0"}}'
            elif self.path == "/api/v1/label/__name__/values":
                body = b'{"status":"success","data":["ceph_health_status"]}'
            elif self.path.startswith("/api/v1/query_range"):
                if "ceph_health_status" in self.path:
                    body = (
                        b'{"status":"success","data":{"resultType":"matrix",'
                        b'"result":[{"metric":{"__name__":"ceph_health_status"},'
                        b'"values":[[1700000000,"0"]]}]}}'
                    )
                else:
                    body = b'{"status":"success","data":{"resultType":"matrix","result":[]}}'
            else:
                self.send_response(404)
                self.end_headers()
                return
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, format: str, *args: object) -> None:
            return

    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), _H)
    port = server.server_address[1]
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    try:
        yield f"http://127.0.0.1:{port}"
    finally:
        server.shutdown()
        server.server_close()
        thread.join(timeout=5)


def _make_agent_cfg(tmp_path: Path, prom_url: str, *, two_agents: bool = False) -> Config:
    prov = tmp_path / "provenance.json"
    prov.write_text(
        json.dumps(
            {
                "images": {
                    "agent": {"image_id": "sha256:agent1"},
                    "transitiond": {"image_id": "sha256:trans1"},
                    "ingress": {"image_id": "sha256:ing1"},
                }
            }
        ),
        encoding="utf-8",
    )
    hosts = [HostConfig(name="h1", address="127.0.0.1", components=["agent", "transitiond"])]
    if two_agents:
        hosts.append(HostConfig(name="h2", address="127.0.0.1", components=["agent"]))
    return Config(
        system="agent",
        evidence_root=str(tmp_path / "ev"),
        s3_endpoints=["http://127.0.0.1:8000"],
        s3_region="default",
        bucket="bench-it",
        target_storage_class="COLD",
        storage_classes=["STANDARD", "COLD"],
        warp_cmd=["warp"],
        warp_version="v1.6.1",
        object_size="4KiB",
        object_count=100,
        put_concurrent=1,
        put_tail_duration="1s",
        get_duration="10s",
        get_concurrent=1,
        list_interval_s=1,
        settle_timeout_s=60,
        stall_window_s=30,
        resettle_timeout_s=60,
        max_container_age_s=3600,
        ceph_cmd=["ceph-wrap"],
        docker_cmd=["docker"],
        ssh=SSHConfig(user="root", options=["-o", "BatchMode=yes"]),
        hosts=hosts,
        agent_config_in_container="/etc/rgw-tiering/agent.json",
        prometheus_url=prom_url,
        prometheus_step_s=15,
        grafana_url="http://127.0.0.1:3000",
        provenance_file=str(prov),
    )


def test_ceph_version_warp_version_and_bucket_helpers() -> None:
    check_ceph_versions(
        b'{"overall":{"ceph version 21.2.2 umbrella":1},"osd":{"ceph version 21.2.2":1}}'
    )
    with pytest.raises(PreflightError, match=r"expected 21\.2\.2"):
        check_ceph_versions(b'{"overall":{"ceph version 18.2.5 reef":1}}')
    with pytest.raises(PreflightError, match="overall"):
        check_ceph_versions(b"{}")

    check_warp_version("warp version v1.6.1", "v1.6.1")
    with pytest.raises(PreflightError, match="mismatch"):
        check_warp_version("warp version v1.5.0", "v1.6.1")

    check_bucket_placement_and_empty(
        b'{"bucket":"b","placement_rule":"intelligent-tiering"}',
        _FakeChecker(empty=True),
        "b",
    )
    with pytest.raises(PreflightError, match="placement rule"):
        check_bucket_placement_and_empty(
            b'{"bucket":"b","placement_rule":"default-placement"}',
            _FakeChecker(empty=True),
            "b",
        )
    with pytest.raises(PreflightError, match="not empty"):
        check_bucket_placement_and_empty(
            b'{"bucket":"b","placement_rule":"intelligent-tiering"}',
            _FakeChecker(empty=False),
            "b",
        )

    cfg = _make_agent_cfg(Path("/tmp"), "")
    assert build_host_cmd(cfg, "127.0.0.1", ["date", "+%s.%N"]) == ["date", "+%s.%N"]
    remote = build_host_cmd(cfg, "node-a", ["echo", "a b"])
    assert remote[0] == "ssh" and remote[-1] == "echo 'a b'"


def test_preflight_agent_sharded_and_validation_errors(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    monkeypatch.setenv("AWS_ACCESS_KEY_ID", "ak")
    monkeypatch.setenv("AWS_SECRET_ACCESS_KEY", "sk")
    now = datetime(2026, 12, 26, 12, 0, 0, tzinfo=UTC)

    def _make_handler(
        *,
        mode_h2: int = 60,
        shard_h1: tuple[int, int] = (2, 0),
        shard_h2: tuple[int, int] = (2, 1),
        image_agent: str = "sha256:agent1",
    ) -> Any:
        def _h(name: str, _argv: list[str]) -> tuple[int, bytes, bytes]:
            if name == "ceph-versions":
                return 0, b'{"overall":{"ceph version 21.2.2 umbrella":4}}', b""
            if name in ("ceph-status", "ceph-health", "ceph-df", "ceph-pools", "rgw-placement"):
                return 0, b"{}", b""
            if name.startswith("date-"):
                return 0, b"1798286400.5\n", b""
            if name.startswith("inspect-"):
                img = image_agent if "agent" in name else "sha256:trans1"
                data = [
                    {
                        "Id": f"cid-{name}",
                        "Image": img,
                        "RestartCount": 0,
                        "State": {"Running": True, "StartedAt": "2026-12-26T11:55:00Z"},
                        "HostConfig": {
                            "LogConfig": {
                                "Type": "json-file",
                                "Config": {"max-size": "256m", "max-file": "4"},
                            }
                        },
                    }
                ]
                return 0, json.dumps(data).encode("utf-8"), b""
            if name == "agent-mode-get-h1":
                return 0, b'{"day_seconds":60}', b""
            if name == "agent-mode-get-h2":
                return 0, json.dumps({"day_seconds": mode_h2}).encode("utf-8"), b""
            if name == "cat-config-h1-agent":
                sc, si = shard_h1
                return (
                    0,
                    json.dumps({"agent_shard_count": sc, "agent_shard_index": si}).encode(),
                    b"",
                )
            if name == "cat-config-h2-agent":
                sc, si = shard_h2
                return (
                    0,
                    json.dumps({"agent_shard_count": sc, "agent_shard_index": si}).encode(),
                    b"",
                )
            if name.startswith("cat-config-"):
                return 0, b'{"ok":true}', b""
            if name == "bucket-stats":
                return 0, b'{"bucket":"bench-it","placement_rule":"intelligent-tiering"}', b""
            if name == "warp-version":
                return 0, b"warp v1.6.1\n", b""
            return 1, b"", f"unexpected call {name}".encode()

        return _h

    with _fake_prom_server() as prom_url:
        # Valid 2-agent sharded run with image mismatch warning
        cfg = _make_agent_cfg(tmp_path, prom_url, two_agents=True)
        stderr = io.StringIO()
        execute_preflight(
            cfg,
            _FakeRunner(_make_handler(image_agent="sha256:other")),  # type: ignore[arg-type]
            "RUN_OK",
            checker=_FakeChecker(empty=True, lc_present=False),
            clock=lambda: now,
            stderr=stderr,
        )
        assert "image ID mismatch" in stderr.getvalue()
        run_dir = tmp_path / "ev" / "RUN_OK"
        manifest = json.loads((run_dir / "manifest.json").read_text(encoding="utf-8"))
        assert manifest["day_seconds"] == 60
        assert manifest["day_seconds_source"] == "agent_mode_get"
        shards = json.loads(
            (run_dir / "preflight" / "agent_shards.json").read_text(encoding="utf-8")
        )
        assert shards == [
            {"host": "h1", "shard_count": 2, "shard_index": 0},
            {"host": "h2", "shard_count": 2, "shard_index": 1},
        ]

        # Disagreement on day_seconds
        with pytest.raises(PreflightError, match="disagree on day_seconds"):
            execute_preflight(
                cfg,
                _FakeRunner(_make_handler(mode_h2=120)),  # type: ignore[arg-type]
                "RUN_DAY_MISMATCH",
                checker=_FakeChecker(empty=True),
                clock=lambda: now,
            )

        # Duplicate shard index
        with pytest.raises(PreflightError, match="share agent_shard_index"):
            execute_preflight(
                cfg,
                _FakeRunner(_make_handler(shard_h2=(2, 0))),  # type: ignore[arg-type]
                "RUN_DUP_SHARD",
                checker=_FakeChecker(empty=True),
                clock=lambda: now,
            )

        # Wrong shard count
        with pytest.raises(PreflightError, match="expected 2"):
            execute_preflight(
                cfg,
                _FakeRunner(_make_handler(shard_h2=(1, 0))),  # type: ignore[arg-type]
                "RUN_BAD_COUNT",
                checker=_FakeChecker(empty=True),
                clock=lambda: now,
            )


def test_preflight_lifecycle_mode(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setenv("AWS_ACCESS_KEY_ID", "ak")
    monkeypatch.setenv("AWS_SECRET_ACCESS_KEY", "sk")
    lc_file = tmp_path / "lc.json"
    lc_file.write_text(
        '{"Rules":[{"ID":"r1","Status":"Enabled","Filter":{"Prefix":""},'
        '"Transitions":[{"Days":1,"StorageClass":"COLD"}]}]}\n',
        encoding="utf-8",
    )
    lc_obj = LifecycleConfig(
        id="r1",
        status="Enabled",
        prefix="",
        transitions=[LifecycleTransition(days=1, storage_class="COLD")],
    )
    with _fake_prom_server() as prom_url:
        cfg = Config(
            system="lifecycle",
            evidence_root=str(tmp_path / "ev"),
            s3_endpoints=["http://127.0.0.1:8000"],
            s3_region="default",
            bucket="bench-lc",
            target_storage_class="COLD",
            storage_classes=["STANDARD", "COLD"],
            lifecycle_config_file=str(lc_file),
            rgw_daemons=["client.rgw.8000"],
            warp_cmd=["warp"],
            warp_version="v1.6.1",
            object_size="4KiB",
            object_count=10,
            put_concurrent=1,
            put_tail_duration="1s",
            get_duration="10s",
            get_concurrent=1,
            list_interval_s=1,
            settle_timeout_s=10,
            stall_window_s=5,
            resettle_timeout_s=10,
            max_container_age_s=60,
            ceph_cmd=["ceph-wrap"],
            docker_cmd=["docker"],
            ssh=SSHConfig(),
            hosts=[HostConfig(name="h1", address="127.0.0.1", components=[])],
            prometheus_url=prom_url,
            prometheus_step_s=15,
            provenance_file="",
            lifecycle=lc_obj,
        )

        def _h(name: str, _argv: list[str]) -> tuple[int, bytes, bytes]:
            if name == "ceph-versions":
                return 0, b'{"overall":{"ceph version 21.2.2 umbrella":4}}', b""
            if name.startswith("date-"):
                return 0, b"1798286400.0\n", b""
            if name.startswith("docker-ps-"):
                return 0, b"", b""
            if name == "rgw-script-get":
                return 0, b"no script exists for context: postrequest\n", b""
            if name.startswith("rgw-config-"):
                return 0, (b"60\n" if name.endswith("rgw_lc_debug_interval") else b"3\n"), b""
            if name == "bucket-stats":
                return 0, b'{"bucket":"bench-lc","placement_rule":"intelligent-tiering"}', b""
            if name == "warp-version":
                return 0, b"warp v1.6.1\n", b""
            return 0, b"{}", b""

        execute_preflight(
            cfg,
            _FakeRunner(_h),  # type: ignore[arg-type]
            "RUN_LC",
            checker=_FakeChecker(empty=True, lc=lc_obj, lc_present=True),
        )
        manifest = json.loads(
            (tmp_path / "ev" / "RUN_LC" / "manifest.json").read_text(encoding="utf-8")
        )
        assert manifest["day_seconds"] == 60
        assert manifest["day_seconds_source"] == "rgw_lc_debug_interval"
        assert (tmp_path / "ev" / "RUN_LC" / "preflight" / "rgw_lc_config.json").is_file()


def test_collect_agent_and_lifecycle(tmp_path: Path) -> None:
    with _fake_prom_server() as prom_url:
        # Agent mode OK
        d_ag = tmp_path / "run_ag"
        d_ag.mkdir()
        (d_ag / "manifest.json").write_text(
            json.dumps({"images": [{"host": "h1", "component": "agent", "container_id": "cid-1"}]}),
            encoding="utf-8",
        )
        (d_ag / "phases.jsonl").write_text(
            '{"phase":"put","event":"start","ts":"2026-10-08T12:00:00Z"}\n'
            '{"phase":"put","event":"end","ts":"2026-10-08T12:05:00Z","status":"OK"}\n',
            encoding="utf-8",
        )
        cfg_ag = _make_agent_cfg(tmp_path, prom_url)
        cfg_ag.hosts = [HostConfig(name="h1", address="127.0.0.1", components=["agent"])]

        def _h_ag(name: str, _argv: list[str]) -> tuple[int, bytes, bytes]:
            if name == "inspect-h1-agent":
                return (
                    0,
                    b'[{"Id":"cid-1","RestartCount":0,'
                    b'"State":{"Running":true,"StartedAt":"2026-10-08T12:00:00Z"},"HostConfig":{}}]',
                    b"",
                )
            if name == "logs-h1-agent":
                return (
                    0,
                    b'2026-10-08T12:00:00Z {"event":"startup","day_seconds":60}\n',
                    b"stderr line\n",
                )
            return 1, b"", b"unexpected"

        run_collect(cfg_ag, d_ag, _FakeRunner(_h_ag))  # type: ignore[arg-type]
        assert json.loads((d_ag / "post" / "collect_errors.json").read_text(encoding="utf-8")) == []
        assert (d_ag / "grafana" / "links.txt").is_file()
        statuses = {
            s["id"]: s["status"]
            for s in json.loads((d_ag / "prometheus" / "status.json").read_text(encoding="utf-8"))
        }
        assert statuses["health"] == "OK"
        assert statuses["pool_objects"] == "EMPTY"

        # Missing startup event on a fresh run dir records error and raises CollectError
        d_lost = tmp_path / "run_lost_head"
        d_lost.mkdir()
        (d_lost / "manifest.json").write_text(
            json.dumps({"images": [{"host": "h1", "component": "agent", "container_id": "cid-1"}]}),
            encoding="utf-8",
        )
        (d_lost / "phases.jsonl").write_text(
            '{"phase":"put","event":"start","ts":"2026-10-08T12:00:00Z"}\n'
            '{"phase":"put","event":"end","ts":"2026-10-08T12:05:00Z","status":"OK"}\n',
            encoding="utf-8",
        )

        def _h_lost_head(name: str, _argv: list[str]) -> tuple[int, bytes, bytes]:
            if name == "inspect-h1-agent":
                return (
                    0,
                    b'[{"Id":"cid-1","RestartCount":0,'
                    b'"State":{"Running":true,"StartedAt":"2026-10-08T12:00:00Z"},"HostConfig":{}}]',
                    b"",
                )
            return 0, b'2026-10-08T12:01:00Z {"event":"job"}\n', b""

        with pytest.raises(CollectError, match="startup event missing"):
            run_collect(cfg_ag, d_lost, _FakeRunner(_h_lost_head))  # type: ignore[arg-type]
        errs = json.loads((d_lost / "post" / "collect_errors.json").read_text(encoding="utf-8"))
        assert any("startup event missing" in e["error"] for e in errs)

        # Lifecycle mode runs the 5 commands
        d_lc = tmp_path / "run_lc"
        d_lc.mkdir()
        (d_lc / "phases.jsonl").write_text(
            '{"phase":"put","event":"start","ts":"2026-10-08T12:00:00Z"}\n'
            '{"phase":"put","event":"end","ts":"2026-10-08T12:05:00Z","status":"OK"}\n',
            encoding="utf-8",
        )
        cfg_lc = _make_agent_cfg(tmp_path, "")
        cfg_lc.system = "lifecycle"
        runner_lc = _FakeRunner(lambda _n, _a: (0, b"{}", b""))
        run_collect(cfg_lc, d_lc, runner_lc)  # type: ignore[arg-type]
        called = {c[0] for c in runner_lc.calls}
        assert called == {
            "rgw-lc-list",
            "rgw-lc-get",
            "bucket-stats",
            "ceph-status",
            "ceph-health",
        }
        for fname in (
            "rgw_lc_list.json",
            "rgw_lc_get.json",
            "bucket_stats.json",
            "ceph_status.json",
            "ceph_health.json",
        ):
            assert (d_lc / "post" / fname).is_file()


def test_preflight_and_collect_cli_validation(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.delenv("AWS_ACCESS_KEY_ID", raising=False)
    monkeypatch.delenv("AWS_SECRET_ACCESS_KEY", raising=False)
    out = io.StringIO()
    err = io.StringIO()
    assert run_cli(["preflight"], stdout=out, stderr=err) == 2
    assert run_cli(["collect"], stdout=out, stderr=err) == 2


def test_strict_readers_types_and_whole_version_matches() -> None:
    # Ceph versions: whole version match and strict section/count types.
    with pytest.raises(PreflightError):
        check_ceph_versions(b'{"overall":{"ceph version 21.2.20 umbrella":1}}')
    with pytest.raises(PreflightError):
        check_ceph_versions(b'{"overall":{"ceph version 21.2.2":"?"}}')
    with pytest.raises(PreflightError):
        check_ceph_versions(b'{"overall":{"ceph version 21.2.2":1},"mon":[]}')
    with pytest.raises(PreflightError):
        check_ceph_versions(b'{"overall":{"ceph version 21.2.2":true}}')

    # Warp version: whole version match (v1.6.10 != v1.6.1).
    with pytest.raises(PreflightError):
        check_warp_version("warp version v1.6.10", "v1.6.1")
    check_warp_version("warp v1.6.1", "v1.6.1")


def test_preflight_and_collect_reject_bad_docker_inspect_types(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    monkeypatch.setenv("AWS_ACCESS_KEY_ID", "ak")
    monkeypatch.setenv("AWS_SECRET_ACCESS_KEY", "sk")
    now = datetime(2026, 12, 26, 12, 0, 0, tzinfo=UTC)

    def _pref_handler(running_val: object, restart_val: object) -> Any:
        def _h(name: str, _argv: list[str]) -> tuple[int, bytes, bytes]:
            if name == "ceph-versions":
                return 0, b'{"overall":{"ceph version 21.2.2 umbrella":1}}', b""
            if name.startswith("date-"):
                return 0, b"1798286400.0\n", b""
            if name.startswith("inspect-"):
                data = [
                    {
                        "Id": "cid-1",
                        "Image": "sha256:agent1",
                        "RestartCount": restart_val,
                        "State": {"Running": running_val, "StartedAt": "2026-12-26T11:55:00Z"},
                        "HostConfig": {
                            "LogConfig": {
                                "Type": "json-file",
                                "Config": {"max-size": "256m", "max-file": "4"},
                            }
                        },
                    }
                ]
                return 0, json.dumps(data).encode("utf-8"), b""
            return 0, b"{}", b""

        return _h

    with _fake_prom_server() as prom_url:
        cfg = _make_agent_cfg(tmp_path, prom_url)
        cfg.hosts = [HostConfig(name="h1", address="127.0.0.1", components=["agent"])]
        # String "false" for Running must fail preflight.
        with pytest.raises(PreflightError):
            execute_preflight(
                cfg,
                _FakeRunner(_pref_handler("false", 0)),  # type: ignore[arg-type]
                "RUN_BAD_RUNNING",
                checker=_FakeChecker(empty=True),
                clock=lambda: now,
            )

        # Collect must reject non-bool Running, non-int RestartCount, and mismatched post_id.
        for label, payload in [
            (
                "str_running",
                b'[{"Id":"cid-1","RestartCount":0,'
                b'"State":{"Running":"false","StartedAt":"2026-10-08T12:00:00Z"},"HostConfig":{}}]',
            ),
            (
                "str_restart",
                b'[{"Id":"cid-1","RestartCount":"bad",'
                b'"State":{"Running":true,"StartedAt":"2026-10-08T12:00:00Z"},"HostConfig":{}}]',
            ),
            (
                "id_mismatch",
                b'[{"Id":"cid-2","RestartCount":0,'
                b'"State":{"Running":true,"StartedAt":"2026-10-08T12:00:00Z"},"HostConfig":{}}]',
            ),
        ]:
            d = tmp_path / f"col_{label}"
            d.mkdir()
            (d / "manifest.json").write_text(
                json.dumps(
                    {"images": [{"host": "h1", "component": "agent", "container_id": "cid-1"}]}
                ),
                encoding="utf-8",
            )
            (d / "phases.jsonl").write_text(
                '{"phase":"put","event":"start","ts":"2026-10-08T12:00:00Z"}\n'
                '{"phase":"put","event":"end","ts":"2026-10-08T12:05:00Z","status":"OK"}\n',
                encoding="utf-8",
            )

            def _h_col(
                name: str, _argv: list[str], body: bytes = payload
            ) -> tuple[int, bytes, bytes]:
                if name == "inspect-h1-agent":
                    return 0, body, b""
                return 0, b'2026-10-08T12:00:00Z {"event":"startup","day_seconds":60}\n', b""

            with pytest.raises(CollectError, match="containers_check"):
                run_collect(cfg, d, _FakeRunner(_h_col))  # type: ignore[arg-type]
            errs = json.loads((d / "post" / "collect_errors.json").read_text(encoding="utf-8"))
            assert any(e["step"] == "containers_check" for e in errs)


def test_collect_bad_prom_response_and_failed_retry_preserves_old_results(tmp_path: Path) -> None:
    class _BadPromHandler(http.server.BaseHTTPRequestHandler):
        mode = "bad_result"

        def do_GET(self) -> None:
            if self.mode == "bad_result":
                body = b'{"status":"success","data":{"result":"bad"}}'
            else:
                body = b'{"status":"success","data":[1,2,3]}'
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, format: str, *args: object) -> None:
            return

    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), _BadPromHandler)
    port = server.server_address[1]
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    try:
        prom_url = f"http://127.0.0.1:{port}"
        cfg = _make_agent_cfg(tmp_path, prom_url)
        cfg.hosts = [HostConfig(name="h1", address="127.0.0.1", components=["agent"])]

        for mode in ("bad_result", "list_data"):
            _BadPromHandler.mode = mode
            d = tmp_path / f"prom_{mode}"
            d.mkdir()
            (d / "manifest.json").write_text(
                json.dumps(
                    {"images": [{"host": "h1", "component": "agent", "container_id": "cid-1"}]}
                ),
                encoding="utf-8",
            )
            (d / "phases.jsonl").write_text(
                '{"phase":"put","event":"start","ts":"2026-10-08T12:00:00Z"}\n'
                '{"phase":"put","event":"end","ts":"2026-10-08T12:05:00Z","status":"OK"}\n',
                encoding="utf-8",
            )

            def _h_ok(name: str, _argv: list[str]) -> tuple[int, bytes, bytes]:
                if name == "inspect-h1-agent":
                    return (
                        0,
                        b'[{"Id":"cid-1","RestartCount":0,'
                        b'"State":{"Running":true,"StartedAt":"2026-10-08T12:00:00Z"},'
                        b'"HostConfig":{}}]',
                        b"",
                    )
                return 0, b'2026-10-08T12:00:00Z {"event":"startup","day_seconds":60}\n', b""

            with pytest.raises(CollectError):
                run_collect(cfg, d, _FakeRunner(_h_ok))  # type: ignore[arg-type]
            statuses = json.loads((d / "prometheus" / "status.json").read_text(encoding="utf-8"))
            assert statuses and all(s["status"] == "ERROR" for s in statuses)
    finally:
        server.shutdown()
        server.server_close()
        thread.join(timeout=5)


def test_collect_inplace_lifecycle_logs_stderr_and_foreign_files(tmp_path: Path) -> None:
    with _fake_prom_server() as prom_url:
        cfg = _make_agent_cfg(tmp_path, prom_url)
        cfg.hosts = [HostConfig(name="h1", address="127.0.0.1", components=["agent"])]

        # Foreign files survive; lone post/manual does NOT suppress collect_errors.json.
        d = tmp_path / "inplace_foreign"
        (d / "post").mkdir(parents=True)
        (d / "prometheus").mkdir(parents=True)
        (d / "grafana").mkdir(parents=True)
        (d / "post" / "manual").write_text("keep-me", encoding="utf-8")
        (d / "prometheus" / "availability.json").write_text('{"ok":true}', encoding="utf-8")
        (d / "prometheus" / "buildinfo.json").write_text('{"version":"2.50"}', encoding="utf-8")
        (d / "grafana" / "manual.png").write_bytes(b"png-bytes")
        (d / "manifest.json").write_text(
            json.dumps({"images": [{"host": "h1", "component": "agent", "container_id": "cid-1"}]}),
            encoding="utf-8",
        )
        (d / "phases.jsonl").write_text(
            '{"phase":"put","event":"start","ts":"2026-10-08T12:00:00Z"}\n'
            '{"phase":"put","event":"end","ts":"2026-10-08T12:05:00Z","status":"OK"}\n',
            encoding="utf-8",
        )
        ok_inspect = (
            b'[{"Id":"cid-1","RestartCount":0,'
            b'"State":{"Running":true,"StartedAt":"2026-10-08T12:00:00Z"},"HostConfig":{}}]'
        )

        # First collect with a failing docker logs MUST still write post/collect_errors.json.
        def _h_fail(name: str, _argv: list[str]) -> tuple[int, bytes, bytes]:
            if name == "inspect-h1-agent":
                return 0, ok_inspect, b""
            return 1, b"", b"logs fail"

        with pytest.raises(CollectError):
            run_collect(cfg, d, _FakeRunner(_h_fail))  # type: ignore[arg-type]
        errs = json.loads((d / "post" / "collect_errors.json").read_text(encoding="utf-8"))
        assert any("docker logs failed" in e["error"] for e in errs)
        assert not (d / "collect.incomplete").exists()
        assert (d / "post" / "manual").read_text(encoding="utf-8") == "keep-me"
        assert (d / "prometheus" / "availability.json").read_text(encoding="utf-8") == '{"ok":true}'
        assert (d / "prometheus" / "buildinfo.json").read_text(encoding="utf-8") == (
            '{"version":"2.50"}'
        )
        assert (d / "grafana" / "manual.png").read_bytes() == b"png-bytes"

        # Succeeding collect with non-empty stderr writes stderr log and clears errors.
        def _h_stderr(name: str, _argv: list[str]) -> tuple[int, bytes, bytes]:
            if name == "inspect-h1-agent":
                return 0, ok_inspect, b""
            return 0, b'2026-10-08T12:00:00Z {"event":"startup","day_seconds":60}\n', b"old\n"

        run_collect(cfg, d, _FakeRunner(_h_stderr))  # type: ignore[arg-type]
        assert json.loads((d / "post" / "collect_errors.json").read_text(encoding="utf-8")) == []
        stderr_log = d / "logs" / "h1" / "rgw-tiering-agent.stderr.log"
        assert stderr_log.read_bytes() == b"old\n"

        # Repeating collect with empty stderr MUST remove the old stderr log.
        def _h_no_stderr(name: str, _argv: list[str]) -> tuple[int, bytes, bytes]:
            if name == "inspect-h1-agent":
                return 0, ok_inspect, b""
            return 0, b'2026-10-08T12:00:00Z {"event":"startup","day_seconds":60}\n', b""

        run_collect(cfg, d, _FakeRunner(_h_no_stderr))  # type: ignore[arg-type]
        assert not stderr_log.exists()
        assert json.loads((d / "post" / "collect_errors.json").read_text(encoding="utf-8")) == []
        assert not (d / "collect.incomplete").exists()
        assert (d / "post" / "manual").read_text(encoding="utf-8") == "keep-me"
        assert (d / "prometheus" / "availability.json").read_text(encoding="utf-8") == '{"ok":true}'

        # Failed repeat in place replaces earlier results and records the error in the file.
        with pytest.raises(CollectError, match="docker logs"):
            run_collect(cfg, d, _FakeRunner(_h_fail))  # type: ignore[arg-type]
        errs_repeat = json.loads((d / "post" / "collect_errors.json").read_text(encoding="utf-8"))
        assert any("docker logs failed" in e["error"] for e in errs_repeat)
        assert not (d / "collect.incomplete").exists()
        assert not (d / "logs" / "h1" / "rgw-tiering-agent.stdout.log").exists()

        # Lifecycle collect MUST create an empty logs/ directory and export cleanly.
        d_lc = tmp_path / "lc_empty_logs"
        d_lc.mkdir()
        (d_lc / "manifest.json").write_text(
            '{"run_id":"LC1","system":"lifecycle","n_observed":1}\n', encoding="utf-8"
        )
        (d_lc / "config").mkdir()
        (d_lc / "config" / "bench.json").write_text(
            '{"system":"lifecycle","storage_classes":["STANDARD","COLD"],'
            '"target_storage_class":"COLD","list_interval_s":1}\n',
            encoding="utf-8",
        )
        (d_lc / "phases.jsonl").write_text(
            '{"phase":"put","event":"start","ts":"2026-10-08T12:00:00Z"}\n'
            '{"phase":"put","event":"end","ts":"2026-10-08T12:05:00Z","status":"OK"}\n',
            encoding="utf-8",
        )
        cfg_lc = _make_agent_cfg(tmp_path, "")
        cfg_lc.system = "lifecycle"

        def _h_lc(_name: str, _argv: list[str]) -> tuple[int, bytes, bytes]:
            return 0, b"{}", b""

        run_collect(cfg_lc, d_lc, _FakeRunner(_h_lc))  # type: ignore[arg-type]
        assert (d_lc / "logs").is_dir()
        assert list((d_lc / "logs").iterdir()) == []
        assert not (d_lc / "collect.incomplete").exists()
        from rgw_tiering_bench.export import export_run

        export_run(d_lc, d_lc / "graphs")
        assert (d_lc / "graphs" / "phases.csv").is_file()


def test_collect_failure_at_each_written_file(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    import os

    from rgw_tiering_bench.compare import run_compare
    from rgw_tiering_bench.export import ExportError, export_run

    ok_inspect = (
        b'[{"Id":"cid-1","RestartCount":0,'
        b'"State":{"Running":true,"StartedAt":"2026-10-08T12:00:00Z"},"HostConfig":{}}]'
    )

    def _h_ok(name: str, _argv: list[str]) -> tuple[int, bytes, bytes]:
        if name == "inspect-h1-agent":
            return 0, ok_inspect, b""
        return (
            0,
            b'2026-10-08T12:00:00Z {"event":"startup","day_seconds":60}\n',
            b"warn\n",
        )

    def _make_run(base: Path) -> None:
        base.mkdir()
        (base / "manifest.json").write_text(
            json.dumps(
                {
                    "run_id": base.name,
                    "system": "agent",
                    "n_observed": 1,
                    "images": [{"host": "h1", "component": "agent", "container_id": "cid-1"}],
                }
            ),
            encoding="utf-8",
        )
        (base / "phases.jsonl").write_text(
            '{"phase":"put","event":"start","ts":"2026-10-08T12:00:00Z"}\n'
            '{"phase":"put","event":"end","ts":"2026-10-08T12:05:00Z","status":"OK"}\n',
            encoding="utf-8",
        )

    with _fake_prom_server() as prom_url:
        cfg = _make_agent_cfg(tmp_path, prom_url)
        cfg.hosts = [HostConfig(name="h1", address="127.0.0.1", components=["agent"])]

        # Discover every file written by a normal agent collect (relative to run dir).
        probe = tmp_path / "probe"
        _make_run(probe)
        run_collect(cfg, probe, _FakeRunner(_h_ok))  # type: ignore[arg-type]
        written_rels = sorted(
            str(p.relative_to(probe))
            for p in probe.rglob("*")
            if p.is_file() and str(p.relative_to(probe)) not in ("manifest.json", "phases.jsonl")
        )
        assert "post/collect_errors.json" in written_rels
        assert "logs/h1/rgw-tiering-agent.stdout.log" in written_rels
        assert "logs/h1/rgw-tiering-agent.stderr.log" in written_rels
        assert "grafana/links.txt" in written_rels
        assert "prometheus/status.json" in written_rels

        real_replace = os.replace
        for idx, rel in enumerate(written_rels):
            d = tmp_path / f"fail_{idx}"
            _make_run(d)
            target_abs = str(d / rel)

            def _fail_target(
                src: str | os.PathLike[str],
                dst: str | os.PathLike[str],
                *,
                _target: str = target_abs,
            ) -> None:
                if str(dst) == _target:
                    raise OSError(f"injected write failure for {_target}")
                real_replace(src, dst)

            monkeypatch.setattr(os, "replace", _fail_target)
            with pytest.raises(CollectError):
                run_collect(cfg, d, _FakeRunner(_h_ok))  # type: ignore[arg-type]
            monkeypatch.setattr(os, "replace", real_replace)

            if rel == "post/collect_errors.json":
                # collect_errors.json failed: collect.incomplete stays and export/compare refuse.
                assert (d / "collect.incomplete").exists()
                with pytest.raises(ExportError, match=r"collect\.incomplete"):
                    export_run(d, d / "graphs")
                code, err = run_compare([str(d), str(d)], str(d / "cmp"))
                assert code == 1 and err is not None and "collect.incomplete" in err
            else:
                assert not (d / "collect.incomplete").exists()
                errs = json.loads((d / "post" / "collect_errors.json").read_text(encoding="utf-8"))
                assert errs, f"expected recorded error when writing {rel} failed"


def test_collect_nanosecond_phase_bounds_and_strict_extra_fields(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    from rgw_tiering_bench.strict_readers import (
        parse_docker_inspect_strict,
        parse_prom_query_response_strict,
    )

    # Strict docker inspect: HostConfig and StartedAt must be present and not null.
    for bad_body in [
        b'[{"Id":"cid-1","RestartCount":false,"State":{"Running":true,"StartedAt":"2026-10-08T12:00:00Z"},"HostConfig":{}}]',
        b'[{"Id":"cid-1","RestartCount":0,"State":{"Running":true,"StartedAt":"2026-10-08T12:00:00Z"}}]',
        b'[{"Id":"cid-1","RestartCount":0,"State":{"Running":true,"StartedAt":"2026-10-08T12:00:00Z"},"HostConfig":null}]',
        b'[{"Id":"cid-1","RestartCount":0,"State":{"Running":true,"StartedAt":"2026-10-08T12:00:00Z"},"HostConfig":[1]}]',
        b'[{"Id":"cid-1","RestartCount":0,"State":{"Running":true,"StartedAt":"2026-10-08T12:00:00Z"},"HostConfig":{"LogConfig":"x"}}]',
        b'[{"Id":"cid-1","RestartCount":0,"State":{"Running":true},"HostConfig":{}}]',
        b'[{"Id":"cid-1","RestartCount":0,"State":{"Running":true,"StartedAt":null},"HostConfig":{}}]',
        b'[{"Id":"cid-1","RestartCount":0,"State":{"Running":true,"StartedAt":42},"HostConfig":{}}]',
    ]:
        with pytest.raises(ValueError):
            parse_docker_inspect_strict(bad_body)

    # Strict Prometheus response: resultType must be present and a string.
    for bad_prom in [
        b'{"status":"success","data":{"resultType":42,"result":[]}}',
        b'{"status":"success","data":{"resultType":null,"result":[{}]}}',
        b'{"status":"success","data":{"result":[{}]}}',
        b'{"status":"success","data":{"resultType":"matrix","result":[null]}}',
    ]:
        st, _, _ = parse_prom_query_response_strict(bad_prom)
        assert st == "ERROR"

    # Boolean RestartCount=false must be rejected as non-integer and fail containers_check.
    monkeypatch.setenv("AWS_ACCESS_KEY_ID", "ak")
    monkeypatch.setenv("AWS_SECRET_ACCESS_KEY", "sk")
    cfg = _make_agent_cfg(tmp_path, "")
    cfg.hosts = [HostConfig(name="h1", address="127.0.0.1", components=["agent"])]
    d_bool = tmp_path / "bool_restart"
    d_bool.mkdir()
    (d_bool / "manifest.json").write_text(
        json.dumps({"images": [{"host": "h1", "component": "agent", "container_id": "cid-1"}]}),
        encoding="utf-8",
    )
    (d_bool / "phases.jsonl").write_text(
        '{"phase":"put","event":"start","ts":"2026-10-08T12:00:00.000000001Z"}\n'
        '{"phase":"put","event":"end","ts":"2026-10-08T12:00:00.000000002Z","status":"OK"}\n',
        encoding="utf-8",
    )

    def _h_bool(name: str, _argv: list[str]) -> tuple[int, bytes, bytes]:
        if name == "inspect-h1-agent":
            return (
                0,
                b'[{"Id":"cid-1","RestartCount":false,'
                b'"State":{"Running":true,"StartedAt":"2026-10-08T12:00:00Z"},"HostConfig":{}}]',
                b"",
            )
        return 0, b'2026-10-08T12:00:00Z {"event":"startup","day_seconds":60}\n', b""

    with pytest.raises(CollectError, match="containers_check"):
        run_collect(cfg, d_bool, _FakeRunner(_h_bool))  # type: ignore[arg-type]

    # 1ns positive interval between put start and put end must NOT be rejected as invalid bounds.
    def _h_ns(name: str, _argv: list[str]) -> tuple[int, bytes, bytes]:
        if name == "inspect-h1-agent":
            return (
                0,
                b'[{"Id":"cid-1","RestartCount":0,'
                b'"State":{"Running":true,"StartedAt":"2026-10-08T12:00:00Z"},"HostConfig":{}}]',
                b"",
            )
        return 0, b'2026-10-08T12:00:00Z {"event":"startup","day_seconds":60}\n', b""

    d_ns = tmp_path / "ns_bounds"
    d_ns.mkdir()
    (d_ns / "manifest.json").write_text(
        json.dumps({"images": [{"host": "h1", "component": "agent", "container_id": "cid-1"}]}),
        encoding="utf-8",
    )
    (d_ns / "phases.jsonl").write_text(
        '{"phase":"put","event":"start","ts":"2026-10-08T12:00:00.000000001Z"}\n'
        '{"phase":"put","event":"end","ts":"2026-10-08T12:00:00.000000002Z","status":"OK"}\n',
        encoding="utf-8",
    )
    run_collect(cfg, d_ns, _FakeRunner(_h_ns))  # type: ignore[arg-type]
    assert json.loads((d_ns / "post" / "collect_errors.json").read_text()) == []


def test_collect_signal_after_last_step_fails_and_keeps_marker(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    from rgw_tiering_bench.io_util import atomic_write_json

    run_dir = tmp_path / "late_signal"
    run_dir.mkdir()
    (run_dir / "phases.jsonl").write_text(
        '{"phase":"put","event":"start","ts":"2026-10-08T12:00:00Z"}\n'
        '{"phase":"put","event":"end","ts":"2026-10-08T12:05:00Z","status":"OK"}\n',
        encoding="utf-8",
    )
    cfg = _make_agent_cfg(tmp_path, "")
    cfg.system = "lifecycle"
    stop = threading.Event()

    def stop_after_last_query(path: Path, *args: Any, **kwargs: Any) -> None:
        atomic_write_json(path, *args, **kwargs)
        if path.name == "status.json":
            stop.set()

    monkeypatch.setattr("rgw_tiering_bench.collect.atomic_write_json", stop_after_last_query)
    runner = _FakeRunner(lambda _name, _argv: (0, b"{}", b""))
    with pytest.raises(CollectError, match="collect interrupted"):
        run_collect(cfg, run_dir, runner, stop_event=stop)  # type: ignore[arg-type]
    assert (run_dir / "collect.incomplete").exists()


def test_collect_cli_sigterm_stops_and_exits_1(tmp_path: Path) -> None:
    import os
    import subprocess
    import sys
    import time

    ev_root = tmp_path / "ev"
    run_dir = ev_root / "R_COL_SIG"
    run_dir.mkdir(parents=True)
    (run_dir / "manifest.json").write_text(
        json.dumps({"images": [{"host": "h1", "component": "agent", "container_id": "cid-1"}]}),
        encoding="utf-8",
    )
    (run_dir / "phases.jsonl").write_text(
        '{"phase":"put","event":"start","ts":"2026-10-08T12:00:00Z"}\n'
        '{"phase":"put","event":"end","ts":"2026-10-08T12:05:00Z","status":"OK"}\n',
        encoding="utf-8",
    )
    started_file = tmp_path / "docker_started"
    fake_docker = tmp_path / "fake_docker.py"
    fake_docker.write_text(
        f"import sys, time\nopen({str(started_file)!r}, 'w').write('1')\ntime.sleep(20)\n",
        encoding="utf-8",
    )
    prov_file = tmp_path / "prov.json"
    prov_file.write_text("{}", encoding="utf-8")
    cfg_path = tmp_path / "bench.json"
    cfg_path.write_text(
        json.dumps(
            {
                "system": "agent",
                "evidence_root": str(ev_root),
                "s3_endpoints": ["http://127.0.0.1:8000"],
                "s3_region": "default",
                "bucket": "b",
                "target_storage_class": "COLD",
                "storage_classes": ["STANDARD", "COLD"],
                "warp_cmd": ["warp"],
                "warp_version": "v1.6.1",
                "object_size": "4KiB",
                "object_count": 10,
                "put_concurrent": 1,
                "put_tail_duration": "1s",
                "get_duration": "10s",
                "get_concurrent": 1,
                "list_interval_s": 1,
                "settle_timeout_s": 10,
                "stall_window_s": 5,
                "resettle_timeout_s": 10,
                "max_container_age_s": 60,
                "ceph_cmd": ["ceph"],
                "docker_cmd": [sys.executable, str(fake_docker)],
                "ssh": {"user": "root", "options": []},
                "hosts": [
                    {
                        "name": "h1",
                        "address": "127.0.0.1",
                        "components": ["agent", "transitiond", "ingress"],
                    }
                ],
                "agent_config_in_container": "/etc/agent.json",
                "prometheus_step_s": 15,
                "provenance_file": str(tmp_path / "prov.json"),
            }
        ),
        encoding="utf-8",
    )
    env = dict(os.environ)
    env["PYTHONPATH"] = str(Path(__file__).resolve().parents[1])
    proc = subprocess.Popen(
        [
            sys.executable,
            "-c",
            "from rgw_tiering_bench.cli import main; main()",
            "collect",
            "--config",
            str(cfg_path),
            "--run",
            "R_COL_SIG",
        ],
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    deadline = time.monotonic() + 5.0
    while not started_file.exists() and time.monotonic() < deadline:
        time.sleep(0.05)
    assert started_file.exists()
    import signal

    proc.send_signal(signal.SIGTERM)
    _, stderr = proc.communicate(timeout=5.0)
    assert proc.returncode == 1, f"rc={proc.returncode}, stderr={stderr}"
    assert (run_dir / "post" / "collect_errors.json").is_file()
    assert (run_dir / "collect.incomplete").exists()
    from rgw_tiering_bench.compare import run_compare
    from rgw_tiering_bench.export import ExportError, export_run

    with pytest.raises(ExportError, match=r"collect\.incomplete"):
        export_run(run_dir, run_dir / "graphs")
    code, err = run_compare([str(run_dir), str(run_dir)], str(run_dir / "cmp"))
    assert code == 1 and err is not None and "collect.incomplete" in err


def test_preflight_lifecycle_sigterm_exits_1_and_checks_stop_before_s3(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    import os
    import subprocess
    import sys
    import threading
    from datetime import UTC, datetime

    from rgw_tiering_bench.config import LifecycleConfig, LifecycleTransition

    # 1. Real SIGTERM during lifecycle rgw-script-get must exit 1 (no traceback / not 130).
    fake_ceph = tmp_path / "fake_ceph.py"
    fake_ceph.write_text(
        "import json, os, signal, sys, time\n"
        "args = sys.argv[1:]\n"
        "if args[:2] == ['ceph', 'versions']:\n"
        "    print(json.dumps({'overall': {'ceph version 21.2.2 (abc) squid (stable)': 1}}))\n"
        "elif args[:3] == ['radosgw-admin', 'script', 'get']:\n"
        "    os.kill(os.getppid(), signal.SIGTERM)\n"
        "    time.sleep(5)\n"
        "else:\n"
        "    print('{}')\n",
        encoding="utf-8",
    )
    fake_docker = tmp_path / "fake_docker.py"
    fake_docker.write_text("import sys\n", encoding="utf-8")
    lc_file = tmp_path / "lc.json"
    lc_file.write_text(
        json.dumps(
            {
                "Rules": [
                    {
                        "ID": "r1",
                        "Status": "Enabled",
                        "Filter": {"Prefix": ""},
                        "Transitions": [{"Days": 1, "StorageClass": "COLD"}],
                    }
                ]
            }
        ),
        encoding="utf-8",
    )
    prov_file = tmp_path / "prov.json"
    prov_file.write_text("{}", encoding="utf-8")
    cfg_path = tmp_path / "bench.json"
    cfg_path.write_text(
        json.dumps(
            {
                "system": "lifecycle",
                "evidence_root": str(tmp_path / "ev"),
                "s3_endpoints": ["http://127.0.0.1:8000"],
                "s3_region": "default",
                "bucket": "b",
                "target_storage_class": "COLD",
                "storage_classes": ["STANDARD", "COLD"],
                "warp_cmd": ["warp"],
                "warp_version": "v1.6.1",
                "object_size": "4KiB",
                "object_count": 10,
                "put_concurrent": 1,
                "put_tail_duration": "1s",
                "get_duration": "10s",
                "get_concurrent": 1,
                "list_interval_s": 1,
                "settle_timeout_s": 10,
                "stall_window_s": 5,
                "resettle_timeout_s": 10,
                "max_container_age_s": 60,
                "ceph_cmd": [sys.executable, str(fake_ceph)],
                "docker_cmd": [sys.executable, str(fake_docker)],
                "ssh": {"user": "root", "options": []},
                "hosts": [{"name": "h1", "address": "127.0.0.1", "components": []}],
                "rgw_daemons": ["client.rgw"],
                "lifecycle_config_file": str(lc_file),
                "prometheus_step_s": 15,
                "provenance_file": str(prov_file),
            }
        ),
        encoding="utf-8",
    )
    env = dict(os.environ)
    env["PYTHONPATH"] = str(Path(__file__).resolve().parents[1])
    env["AWS_ACCESS_KEY_ID"] = "ak"
    env["AWS_SECRET_ACCESS_KEY"] = "sk"
    res = subprocess.run(
        [
            sys.executable,
            "-c",
            "from rgw_tiering_bench.cli import main; main()",
            "preflight",
            "--config",
            str(cfg_path),
        ],
        env=env,
        capture_output=True,
        text=True,
        timeout=15.0,
    )
    assert res.returncode == 1, f"rc={res.returncode}, stderr={res.stderr}"
    assert "preflight error: preflight interrupted" in res.stderr
    assert "Traceback" not in res.stderr

    # 2. stop_event set during is_bucket_empty must prevent get_bucket_lifecycle S3 call.
    monkeypatch.setenv("AWS_ACCESS_KEY_ID", "ak")
    monkeypatch.setenv("AWS_SECRET_ACCESS_KEY", "sk")
    stop = threading.Event()
    lc_calls = {"n": 0}

    class _StopAfterEmpty:
        def is_bucket_empty(self, _bucket: str) -> bool:
            stop.set()
            return True

        def get_bucket_lifecycle(self, _bucket: str) -> tuple[LifecycleConfig | None, bool]:
            lc_calls["n"] += 1
            return (
                LifecycleConfig(
                    id="r1",
                    status="Enabled",
                    prefix="",
                    transitions=[LifecycleTransition(days=1, storage_class="COLD")],
                ),
                True,
            )

    cfg = _make_agent_cfg(tmp_path, "")
    cfg.system = "lifecycle"
    cfg.hosts = [HostConfig(name="h1", address="127.0.0.1", components=[])]
    cfg.rgw_daemons = ["client.rgw"]
    cfg.provenance_file = ""
    cfg.lifecycle = LifecycleConfig(
        id="r1",
        status="Enabled",
        prefix="",
        transitions=[LifecycleTransition(days=1, storage_class="COLD")],
    )

    def _h_lc(name: str, _argv: list[str]) -> tuple[int, bytes, bytes]:
        if name == "ceph-versions":
            return (
                0,
                json.dumps({"overall": {"ceph version 21.2.2 (abc) squid (stable)": 1}}).encode(),
                b"",
            )
        if name == "date-h1":
            return 0, b"1791460800.0\n", b""
        if name == "rgw-script-get":
            return 0, b"no script exists for context: postrequest\n", b""
        if name == "rgw-config-client.rgw-rgw_lc_debug_interval":
            return 0, b"60\n", b""
        if name == "bucket-stats":
            return 0, b'{"placement_rule":"intelligent-tiering"}', b""
        if name == "docker-ps-h1":
            return 0, b"", b""
        return 0, b"{}", b""

    with pytest.raises(PreflightError, match="interrupted"):
        execute_preflight(
            cfg,
            _FakeRunner(_h_lc),  # type: ignore[arg-type]
            "R_LC_STOP_S3",
            checker=_StopAfterEmpty(),
            clock=lambda: datetime(2026, 10, 8, 12, 0, 0, tzinfo=UTC),
            stop_event=stop,
        )
    assert lc_calls["n"] == 0


def test_collect_late_signal_before_publish_keeps_incomplete_marker(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    import os
    import threading

    d = tmp_path / "late_sig"
    d.mkdir()
    (d / "phases.jsonl").write_text(
        '{"phase":"put","event":"start","ts":"2026-10-08T12:00:00Z"}\n'
        '{"phase":"put","event":"end","ts":"2026-10-08T12:05:00Z","status":"OK"}\n',
        encoding="utf-8",
    )
    cfg = _make_agent_cfg(tmp_path, "")
    cfg.system = "lifecycle"
    stop = threading.Event()
    real_replace = os.replace

    def _set_stop_on_ce_publish(src: str | os.PathLike[str], dst: str | os.PathLike[str]) -> None:
        if str(dst) == str(d / "post" / "collect_errors.json"):
            stop.set()
        real_replace(src, dst)

    monkeypatch.setattr(os, "replace", _set_stop_on_ce_publish)

    def _h_lc(_name: str, _argv: list[str]) -> tuple[int, bytes, bytes]:
        return 0, b"{}", b""

    with pytest.raises(CollectError, match="interrupted"):
        run_collect(cfg, d, _FakeRunner(_h_lc), stop_event=stop)  # type: ignore[arg-type]
    assert (d / "post" / "collect_errors.json").is_file()
    assert (d / "collect.incomplete").exists()


def test_collect_manifest_wrong_types_recorded_and_null_images_empty(tmp_path: Path) -> None:
    cfg = _make_agent_cfg(tmp_path, "")
    cfg.system = "lifecycle"

    def _h_lc(_name: str, _argv: list[str]) -> tuple[int, bytes, bytes]:
        return 0, b"{}", b""

    for label, payload, expect_err in [
        ("obj_images", '{"images":{}}', True),
        ("int_images", '{"images":3}', True),
        ("bad_entry", '{"images":[{"host":1}]}', True),
        ("null_images", '{"images":null}', False),
    ]:
        d = tmp_path / label
        d.mkdir()
        (d / "manifest.json").write_text(payload, encoding="utf-8")
        (d / "phases.jsonl").write_text(
            '{"phase":"put","event":"start","ts":"2026-10-08T12:00:00Z"}\n'
            '{"phase":"put","event":"end","ts":"2026-10-08T12:05:00Z","status":"OK"}\n',
            encoding="utf-8",
        )
        if expect_err:
            with pytest.raises(CollectError, match="manifest"):
                run_collect(cfg, d, _FakeRunner(_h_lc))  # type: ignore[arg-type]
            errs = json.loads((d / "post" / "collect_errors.json").read_text(encoding="utf-8"))
            assert any(e["step"] == "manifest" for e in errs), errs
            assert not (d / "collect.incomplete").exists()
        else:
            run_collect(cfg, d, _FakeRunner(_h_lc))  # type: ignore[arg-type]
            assert (
                json.loads((d / "post" / "collect_errors.json").read_text(encoding="utf-8")) == []
            )

    # An invalid entry later in images[] must discard ALL decoded IDs so collect falls back
    # to preflight/containers/<host>/rgw-tiering-<comp>.json.
    cfg_ag = _make_agent_cfg(tmp_path, "")
    cfg_ag.hosts = [HostConfig(name="h1", address="127.0.0.1", components=["agent"])]
    d_fb = tmp_path / "manifest_discard_all"
    (d_fb / "preflight" / "containers" / "h1").mkdir(parents=True)
    ok_inspect = (
        b'[{"Id":"cid-fallback","RestartCount":0,'
        b'"State":{"Running":true,"StartedAt":"2026-10-08T12:00:00Z"},"HostConfig":{}}]'
    )
    (d_fb / "preflight" / "containers" / "h1" / "rgw-tiering-agent.json").write_bytes(ok_inspect)
    (d_fb / "manifest.json").write_text(
        '{"images":[{"host":"h1","component":"agent","container_id":"bad-partial"},3]}',
        encoding="utf-8",
    )
    (d_fb / "phases.jsonl").write_text(
        '{"phase":"put","event":"start","ts":"2026-10-08T12:00:00Z"}\n'
        '{"phase":"put","event":"end","ts":"2026-10-08T12:05:00Z","status":"OK"}\n',
        encoding="utf-8",
    )

    def _h_ag(name: str, _argv: list[str]) -> tuple[int, bytes, bytes]:
        if name == "inspect-h1-agent":
            return 0, ok_inspect, b""
        return 0, b'2026-10-08T12:00:00Z {"event":"startup","day_seconds":60}\n', b""

    with pytest.raises(CollectError, match="manifest"):
        run_collect(cfg_ag, d_fb, _FakeRunner(_h_ag))  # type: ignore[arg-type]
    checks = json.loads((d_fb / "post" / "containers_check.json").read_text(encoding="utf-8"))
    assert checks[0]["preflight_id"] == "cid-fallback"
    assert checks[0]["ok"] is True


def test_collect_write_errors_do_not_mask_inspect_or_drop_stderr(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    import os

    cfg = _make_agent_cfg(tmp_path, "")
    cfg.hosts = [HostConfig(name="h1", address="127.0.0.1", components=["agent"])]
    ok_inspect = (
        b'[{"Id":"cid-1","RestartCount":0,'
        b'"State":{"Running":true,"StartedAt":"2026-10-08T12:00:00Z"},"HostConfig":{}}]'
    )

    def _h_ok(name: str, _argv: list[str]) -> tuple[int, bytes, bytes]:
        if name == "inspect-h1-agent":
            return 0, ok_inspect, b""
        return 0, b'2026-10-08T12:00:00Z {"event":"startup","day_seconds":60}\n', b"stderr-keep\n"

    def _prep(name: str) -> Path:
        d = tmp_path / name
        d.mkdir()
        (d / "manifest.json").write_text(
            json.dumps({"images": [{"host": "h1", "component": "agent", "container_id": "cid-1"}]}),
            encoding="utf-8",
        )
        (d / "phases.jsonl").write_text(
            '{"phase":"put","event":"start","ts":"2026-10-08T12:00:00Z"}\n'
            '{"phase":"put","event":"end","ts":"2026-10-08T12:05:00Z","status":"OK"}\n',
            encoding="utf-8",
        )
        return d

    real_replace = os.replace

    # 1. Failing inspect write records a file error, still parses inspect, no mismatch.
    d_insp = _prep("fail_insp_write")
    insp_target = str(d_insp / "post" / "containers" / "h1" / "rgw-tiering-agent.json")

    def _fail_insp(src: str | os.PathLike[str], dst: str | os.PathLike[str]) -> None:
        if str(dst) == insp_target:
            raise OSError("disk full")
        real_replace(src, dst)

    monkeypatch.setattr(os, "replace", _fail_insp)
    with pytest.raises(CollectError):
        run_collect(cfg, d_insp, _FakeRunner(_h_ok))  # type: ignore[arg-type]
    monkeypatch.setattr(os, "replace", real_replace)
    errs_insp = json.loads((d_insp / "post" / "collect_errors.json").read_text(encoding="utf-8"))
    assert any("failed to write inspect json" in e["error"] for e in errs_insp), errs_insp
    assert not any(e["step"] == "containers_check" for e in errs_insp), errs_insp
    checks = json.loads((d_insp / "post" / "containers_check.json").read_text(encoding="utf-8"))
    assert checks[0]["ok"] is True

    # 2. Failing stdout.log write records file error and still writes stderr.log independently.
    d_logs = _prep("fail_stdout_write")
    stdout_target = str(d_logs / "logs" / "h1" / "rgw-tiering-agent.stdout.log")

    def _fail_stdout(src: str | os.PathLike[str], dst: str | os.PathLike[str]) -> None:
        if str(dst) == stdout_target:
            raise OSError("disk full")
        real_replace(src, dst)

    monkeypatch.setattr(os, "replace", _fail_stdout)
    with pytest.raises(CollectError):
        run_collect(cfg, d_logs, _FakeRunner(_h_ok))  # type: ignore[arg-type]
    monkeypatch.setattr(os, "replace", real_replace)
    errs_logs = json.loads((d_logs / "post" / "collect_errors.json").read_text(encoding="utf-8"))
    assert any("failed to write stdout log" in e["error"] for e in errs_logs), errs_logs
    assert (
        d_logs / "logs" / "h1" / "rgw-tiering-agent.stderr.log"
    ).read_bytes() == b"stderr-keep\n"
