# SPDX-License-Identifier: LGPL-2.1-or-later
"""Tests for warp put/get arguments, env-only credentials, analyze warnings, and listings."""

from __future__ import annotations

import io
import json
import os
from datetime import UTC, datetime
from pathlib import Path

import pytest

from rgw_tiering_bench.cli import run_cli
from rgw_tiering_bench.config import Config, ConfigError, SSHConfig
from rgw_tiering_bench.phases import Recorder, read_all
from rgw_tiering_bench.runner import Runner
from rgw_tiering_bench.warp import (
    BucketObject,
    WarpError,
    build_warp_get_args,
    build_warp_put_args,
    get_s3_credentials,
    get_warp_env,
    run_get,
    run_put,
)


def _make_config(*, use_https: bool = False, warp_cmd: list[str] | None = None) -> Config:
    endpoints = (
        ["https://rgw-1:8080", "https://rgw-2:8080"]
        if use_https
        else ["http://rgw-1:8080", "http://rgw-2:8080"]
    )
    return Config(
        system="agent",
        evidence_root="/tmp/ev",
        s3_endpoints=endpoints,
        s3_region="default",
        bucket="bench-it",
        target_storage_class="GLACIER",
        storage_classes=["STANDARD", "COLD", "GLACIER"],
        warp_cmd=warp_cmd if warp_cmd is not None else ["warp"],
        warp_version="v1.6.1",
        object_size="4KiB",
        object_count=100,
        put_concurrent=64,
        put_tail_duration="1s",
        get_duration="5m",
        get_concurrent=64,
        list_interval_s=10,
        settle_timeout_s=60,
        stall_window_s=30,
        resettle_timeout_s=60,
        max_container_age_s=3600,
        ceph_cmd=["ceph"],
        docker_cmd=["docker"],
        ssh=SSHConfig(),
        hosts=[],
        prometheus_step_s=15,
        provenance_file="/tmp/prov.json",
    )


class _FakeLister:
    def __init__(self, objs: list[BucketObject], err: Exception | None = None) -> None:
        self._objs = objs
        self._err = err

    def list_all_objects(self, bucket: str) -> list[BucketObject]:
        del bucket
        if self._err is not None:
            raise self._err
        return list(self._objs)


def _make_objects(count: int, sc: str = "STANDARD") -> list[BucketObject]:
    return [BucketObject(key=f"obj-{i}", storage_class=sc) for i in range(count)]


def _create_fake_warp(
    directory: Path,
    *,
    create_benchdata: bool = True,
    analyze_exit: int = 0,
    break_commands: bool = False,
    analyze_as_dir: bool = False,
    break_manifest: bool = False,
) -> Path:
    script_path = directory / "fake_warp.sh"
    manifest_path = directory / "manifest.json"
    body = (
        "#!/bin/sh\n"
        'if [ "$1" = "analyze" ]; then\n'
        '  echo \'{"analyze_key":"analyze_val"}\'\n'
        f"  exit {analyze_exit}\n"
        "fi\n"
        f'if [ "{"true" if create_benchdata else "false"}" = "true" ]; then\n'
        '  for arg in "$@"; do\n'
        '    case "$arg" in\n'
        f'      *warp-put*) mkdir -p "{directory}/warp/put"; '
        f'touch "{directory}/warp/put/warp-put.csv.zst"'
        f"{f'; mkdir -p {directory}/warp/put/analyze.json' if analyze_as_dir else ''} ;;\n"
        f'      *warp-get*) mkdir -p "{directory}/warp/get"; '
        f'touch "{directory}/warp/get/warp-get.csv.zst"'
        f"{f'; mkdir -p {directory}/warp/get/analyze.json' if analyze_as_dir else ''} ;;\n"
        "    esac\n"
        "  done\n"
        "fi\n"
        f'if [ "{"true" if break_commands else "false"}" = "true" ]; then\n'
        f'  rm -rf "{directory}/commands"; touch "{directory}/commands"\n'
        "fi\n"
        f'if [ "{"true" if break_manifest else "false"}" = "true" ]; then\n'
        f'  rm -f "{manifest_path}"; mkdir -p "{manifest_path}"\n'
        "fi\n"
        "exit 0\n"
    )
    script_path.write_text(body, encoding="utf-8")
    script_path.chmod(0o755)
    return script_path


def test_warp_argv_order_tls_and_no_secrets(monkeypatch: pytest.MonkeyPatch) -> None:
    fake_ak = "AKIAFAKEACCESSKEY123"
    fake_sk = "FakeSecretKeyWithChars1234567890/abc=="
    monkeypatch.setenv("AWS_ACCESS_KEY_ID", fake_ak)
    monkeypatch.setenv("AWS_SECRET_ACCESS_KEY", fake_sk)

    args_put = build_warp_put_args(_make_config(use_https=False), "/tmp/put-bench")
    assert args_put == [
        "warp",
        "get",
        "--host",
        "rgw-1:8080,rgw-2:8080",
        "--host-select",
        "roundrobin",
        "--lookup",
        "path",
        "--region",
        "default",
        "--bucket",
        "bench-it",
        "--objects",
        "100",
        "--obj.size",
        "4KiB",
        "--concurrent",
        "64",
        "--duration",
        "1s",
        "--noclear",
        "--full",
        "--benchdata",
        "/tmp/put-bench",
    ]

    args_get = build_warp_get_args(_make_config(use_https=True), "/tmp/get-bench")
    assert args_get == [
        "warp",
        "get",
        "--host",
        "rgw-1:8080,rgw-2:8080",
        "--host-select",
        "roundrobin",
        "--tls",
        "--lookup",
        "path",
        "--region",
        "default",
        "--bucket",
        "bench-it",
        "--list-existing",
        "--concurrent",
        "64",
        "--duration",
        "5m",
        "--noclear",
        "--full",
        "--benchdata",
        "/tmp/get-bench",
    ]

    for arg in [*args_put, *args_get]:
        assert fake_ak not in arg
        assert fake_sk not in arg


def test_warp_env_propagation_and_redaction(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    monkeypatch.setenv("WARP_ACCESS_KEY", "PARENT_WRONG_AK")
    monkeypatch.setenv("WARP_SECRET_KEY", "PARENT_WRONG_SK")
    monkeypatch.setenv("AWS_ACCESS_KEY_ID", "CORRECT_AWS_AK")
    monkeypatch.setenv("AWS_SECRET_ACCESS_KEY", "CORRECT_AWS_SK_12345678")

    env_out = tmp_path / "child_env.txt"
    fake_warp = tmp_path / "fake_warp.sh"
    fake_warp.write_text(
        f'#!/bin/sh\necho "$WARP_ACCESS_KEY" > "{env_out}"\n'
        f'echo "$WARP_SECRET_KEY" >> "{env_out}"\n',
        encoding="utf-8",
    )
    fake_warp.chmod(0o755)

    runner = Runner(tmp_path)
    from rgw_tiering_bench.runner import RunOpts

    runner.run("test-fake-warp", [str(fake_warp)], RunOpts(env=get_warp_env()))
    assert env_out.read_text(encoding="utf-8").splitlines() == [
        "CORRECT_AWS_AK",
        "CORRECT_AWS_SK_12345678",
    ]

    transcript = (tmp_path / "commands" / "0001-test-fake-warp.json").read_text(encoding="utf-8")
    assert "CORRECT_AWS_SK_12345678" not in transcript


def test_missing_aws_credentials_raises_config_error(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.delenv("AWS_ACCESS_KEY_ID", raising=False)
    monkeypatch.setenv("AWS_SECRET_ACCESS_KEY", "sk")
    with pytest.raises(ConfigError):
        get_s3_credentials()

    monkeypatch.setenv("AWS_ACCESS_KEY_ID", "ak")
    monkeypatch.delenv("AWS_SECRET_ACCESS_KEY", raising=False)
    with pytest.raises(ConfigError):
        get_s3_credentials()


def test_warp_put_failure_records_failed_phase(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    monkeypatch.setenv("AWS_ACCESS_KEY_ID", "dummy_ak")
    monkeypatch.setenv("AWS_SECRET_ACCESS_KEY", "dummy_sk")
    (tmp_path / "manifest.json").write_text('{"object_count":100}', encoding="utf-8")
    fail_script = tmp_path / "fail.sh"
    fail_script.write_text("#!/bin/sh\nexit 1\n", encoding="utf-8")
    fail_script.chmod(0o755)

    cfg = _make_config(warp_cmd=[str(fail_script)])
    with pytest.raises(WarpError):
        run_put(cfg, tmp_path, Runner(tmp_path), Recorder(tmp_path), _FakeLister([]))

    records = read_all(tmp_path / "phases.jsonl")
    assert any(r.phase == "put" and r.event == "end" and r.status == "FAILED" for r in records)


def test_warp_put_listing_match_mismatch_benchdata_and_nonempty(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    monkeypatch.setenv("AWS_ACCESS_KEY_ID", "dummy_ak")
    monkeypatch.setenv("AWS_SECRET_ACCESS_KEY", "dummy_sk")

    # 1. Listing count mismatch -> FAILED
    d1 = tmp_path / "mismatch"
    d1.mkdir()
    (d1 / "manifest.json").write_text('{"object_count":100}', encoding="utf-8")
    s1 = _create_fake_warp(d1)
    with pytest.raises(WarpError, match="99 != expected object_count 100"):
        run_put(
            _make_config(warp_cmd=[str(s1)]),
            d1,
            Runner(d1),
            Recorder(d1),
            _FakeLister(_make_objects(99)),
        )
    assert any(
        r.phase == "put" and r.event == "end" and r.status == "FAILED"
        for r in read_all(d1 / "phases.jsonl")
    )

    # 2. Match -> OK and manifest n_observed=100
    d2 = tmp_path / "match"
    d2.mkdir()
    (d2 / "manifest.json").write_text('{"object_count":100}', encoding="utf-8")
    s2 = _create_fake_warp(d2)
    run_put(
        _make_config(warp_cmd=[str(s2)]),
        d2,
        Runner(d2),
        Recorder(d2),
        _FakeLister(_make_objects(100)),
        clock=lambda: datetime(2026, 10, 8, 12, 0, 0, tzinfo=UTC),
    )
    manifest = json.loads((d2 / "manifest.json").read_text(encoding="utf-8"))
    assert manifest["n_observed"] == 100
    assert (d2 / "warp" / "put" / "listing.json").exists()
    assert (d2 / "warp" / "put" / "analyze.json").exists()
    assert any(
        r.phase == "put" and r.event == "end" and r.status == "OK"
        for r in read_all(d2 / "phases.jsonl")
    )

    # 3. Missing benchdata -> FAILED
    d3 = tmp_path / "nobench"
    d3.mkdir()
    (d3 / "manifest.json").write_text('{"object_count":100}', encoding="utf-8")
    s3 = _create_fake_warp(d3, create_benchdata=False)
    with pytest.raises(WarpError, match="benchdata file not found"):
        run_put(
            _make_config(warp_cmd=[str(s3)]),
            d3,
            Runner(d3),
            Recorder(d3),
            _FakeLister([]),
        )

    # 4. Non-empty warp/put beforehand -> error, no phase written
    d4 = tmp_path / "nonempty"
    (d4 / "warp" / "put").mkdir(parents=True)
    (d4 / "manifest.json").write_text('{"object_count":100}', encoding="utf-8")
    (d4 / "warp" / "put" / "old.txt").write_text("old", encoding="utf-8")
    with pytest.raises(WarpError, match="non-empty"):
        run_put(_make_config(), d4, Runner(d4), Recorder(d4), _FakeLister([]))
    assert not (d4 / "phases.jsonl").exists()


@pytest.mark.parametrize("phase", ["put", "get"])
def test_warp_analyze_edge_cases(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, phase: str
) -> None:
    monkeypatch.setenv("AWS_ACCESS_KEY_ID", "dummy_ak")
    monkeypatch.setenv("AWS_SECRET_ACCESS_KEY", "dummy_sk")

    def _invoke(d: Path, script: Path) -> None:
        cfg = _make_config(warp_cmd=[str(script)])
        if phase == "put":
            run_put(cfg, d, Runner(d), Recorder(d), _FakeLister(_make_objects(100)))
        else:
            run_get(cfg, d, Runner(d), Recorder(d))

    # analyze.json is a directory -> FAILED
    d1 = tmp_path / f"{phase}_dir"
    d1.mkdir()
    (d1 / "manifest.json").write_text('{"object_count":100}', encoding="utf-8")
    with pytest.raises(WarpError):
        _invoke(d1, _create_fake_warp(d1, analyze_as_dir=True))
    assert any(
        r.phase == phase and r.event == "end" and r.status == "FAILED"
        for r in read_all(d1 / "phases.jsonl")
    )

    # analyze exit 1 and manifest cannot be updated -> FAILED
    d2 = tmp_path / f"{phase}_manifest_fail"
    d2.mkdir()
    (d2 / "manifest.json").write_text('{"object_count":100}', encoding="utf-8")
    with pytest.raises(WarpError):
        _invoke(d2, _create_fake_warp(d2, analyze_exit=1, break_manifest=True))
    assert any(
        r.phase == phase and r.event == "end" and r.status == "FAILED"
        for r in read_all(d2 / "phases.jsonl")
    )

    # commands/ unwritable when analyze runs -> FAILED
    d3 = tmp_path / f"{phase}_cmd_fail"
    d3.mkdir()
    (d3 / "manifest.json").write_text('{"object_count":100}', encoding="utf-8")
    with pytest.raises(WarpError):
        _invoke(d3, _create_fake_warp(d3, break_commands=True))
    assert any(
        r.phase == phase and r.event == "end" and r.status == "FAILED"
        for r in read_all(d3 / "phases.jsonl")
    )

    # analyze exit 1, writes succeed -> OK + warning with existing transcript path
    d4 = tmp_path / f"{phase}_warn_ok"
    d4.mkdir()
    (d4 / "manifest.json").write_text('{"object_count":100}', encoding="utf-8")
    _invoke(d4, _create_fake_warp(d4, analyze_exit=1))
    assert any(
        r.phase == phase and r.event == "end" and r.status == "OK"
        for r in read_all(d4 / "phases.jsonl")
    )
    manifest = json.loads((d4 / "manifest.json").read_text(encoding="utf-8"))
    warning = manifest["warnings"][-1]
    assert warning["phase"] == phase
    assert "warp analyze failed" in warning["warning"]
    assert warning["transcript"].startswith("commands/")
    assert warning["transcript"].endswith(f"-warp-analyze-{phase}.json")
    assert (d4 / warning["transcript"]).is_file()


def test_warp_cli_missing_creds_and_lifecycle_reject(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    monkeypatch.delenv("AWS_ACCESS_KEY_ID", raising=False)
    monkeypatch.delenv("AWS_SECRET_ACCESS_KEY", raising=False)
    err = io.StringIO()
    out = io.StringIO()
    assert run_cli(["warp", "put", "--run", "R1"], stdout=out, stderr=err) == 2
    assert run_cli(["warp", "get", "--run", "R1"], stdout=out, stderr=err) == 2

    cfg_path = tmp_path / "bench.json"
    cfg_data = {
        "system": "lifecycle",
        "evidence_root": str(tmp_path / "ev"),
        "s3_endpoints": ["http://127.0.0.1:8000"],
        "s3_region": "default",
        "bucket": "b",
        "target_storage_class": "COLD",
        "storage_classes": ["STANDARD", "COLD"],
        "lifecycle_config_file": str(tmp_path / "lc.json"),
        "rgw_daemons": ["client.rgw.8000"],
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
        "docker_cmd": ["docker"],
        "ssh": {"user": "root", "options": []},
        "hosts": [{"name": "h1", "address": "127.0.0.1", "components": []}],
        "prometheus_step_s": 15,
        "provenance_file": str(tmp_path / "prov.json"),
    }
    (tmp_path / "lc.json").write_text(
        '{"Rules":[{"ID":"r1","Status":"Enabled","Filter":{"Prefix":""},'
        '"Transitions":[{"Days":1,"StorageClass":"COLD"}]}]}\n',
        encoding="utf-8",
    )
    cfg_path.write_text(json.dumps(cfg_data), encoding="utf-8")
    monkeypatch.setenv("AWS_ACCESS_KEY_ID", "ak")
    monkeypatch.setenv("AWS_SECRET_ACCESS_KEY", "sk")
    err = io.StringIO()
    assert (
        run_cli(["warp", "get", "--config", str(cfg_path), "--run", "R1"], stdout=out, stderr=err)
        == 2
    )
    assert "lifecycle" in err.getvalue()
    assert not (tmp_path / "ev" / "R1" / "phases.jsonl").exists()
    del os.environ["AWS_ACCESS_KEY_ID"]


@pytest.mark.parametrize("sig_name", ["SIGTERM", "SIGINT"])
def test_warp_cli_signal_kills_group_records_failed_and_exits_1(
    tmp_path: Path, sig_name: str
) -> None:
    import signal
    import subprocess
    import sys
    import time

    ev_root = tmp_path / "ev"
    run_dir = ev_root / "R_SIG"
    run_dir.mkdir(parents=True)
    (run_dir / "manifest.json").write_text('{"run_id":"R_SIG","system":"agent"}', encoding="utf-8")

    pid_file = tmp_path / "grandchild.pid"
    started_file = tmp_path / "started"
    fake_warp = tmp_path / "slow_warp.py"
    fake_warp.write_text(
        "import signal, subprocess, sys, time\n"
        "c = subprocess.Popen([sys.executable, '-c', "
        "'import signal, time; signal.signal(signal.SIGTERM, signal.SIG_IGN); time.sleep(20)'])\n"
        f"open({str(pid_file)!r}, 'w').write(str(c.pid))\n"
        f"open({str(started_file)!r}, 'w').write('1')\n"
        "time.sleep(20)\n",
        encoding="utf-8",
    )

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
                "warp_cmd": [sys.executable, str(fake_warp)],
                "warp_version": "v1.6.1",
                "object_size": "4KiB",
                "object_count": 10,
                "put_concurrent": 1,
                "put_tail_duration": "1s",
                "get_duration": "30s",
                "get_concurrent": 1,
                "list_interval_s": 1,
                "settle_timeout_s": 10,
                "stall_window_s": 5,
                "resettle_timeout_s": 10,
                "max_container_age_s": 60,
                "ceph_cmd": ["ceph"],
                "docker_cmd": ["docker"],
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
    env["AWS_ACCESS_KEY_ID"] = "ak"
    env["AWS_SECRET_ACCESS_KEY"] = "sk"
    env["PYTHONPATH"] = str(Path(__file__).resolve().parents[1])
    proc = subprocess.Popen(
        [
            sys.executable,
            "-c",
            "from rgw_tiering_bench.cli import main; main()",
            "warp",
            "get",
            "--config",
            str(cfg_path),
            "--run",
            "R_SIG",
        ],
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    deadline = time.monotonic() + 5.0
    while not started_file.exists() and time.monotonic() < deadline:
        time.sleep(0.05)
    assert started_file.exists(), "fake warp did not start in time"

    sig = getattr(signal, sig_name)
    proc.send_signal(sig)
    _, stderr = proc.communicate(timeout=5.0)
    assert proc.returncode == 1, f"{sig_name}: rc={proc.returncode}, stderr={stderr}"
    assert "KeyboardInterrupt" not in stderr

    child_pid = int(pid_file.read_text(encoding="utf-8").strip())
    alive = True
    kill_deadline = time.monotonic() + 2.0
    while time.monotonic() < kill_deadline:
        try:
            os.kill(child_pid, 0)
        except ProcessLookupError:
            alive = False
            break
        time.sleep(0.05)
    if alive:
        os.kill(child_pid, 9)
    assert not alive, f"grandchild {child_pid} survived {sig_name}"

    records = read_all(run_dir / "phases.jsonl")
    assert any(r.phase == "get" and r.event == "end" and r.status == "FAILED" for r in records)


def test_warp_put_get_and_analyze_pass_timeout_above_duration(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    monkeypatch.setenv("AWS_ACCESS_KEY_ID", "dummy_ak")
    monkeypatch.setenv("AWS_SECRET_ACCESS_KEY", "dummy_sk")

    from rgw_tiering_bench.runner import RunOpts, RunResult

    seen: list[tuple[str, float | None]] = []

    class _RecordingRunner(Runner):
        def run(self, name: str, argv: object, opts: RunOpts | None = None) -> RunResult:
            seen.append((name, opts.timeout_s if opts is not None else None))
            if name == "warp-put":
                p = tmp_path / "warp" / "put" / "warp-put.csv.zst"
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_bytes(b"")
            elif name == "warp-get":
                p = tmp_path / "warp" / "get" / "warp-get.csv.zst"
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_bytes(b"")
            return RunResult(seq=1, transcript_file="t.json", exit_code=0, stdout=b"{}", stderr=b"")

    (tmp_path / "manifest.json").write_text('{"object_count":100}', encoding="utf-8")
    cfg = _make_config()
    runner = _RecordingRunner(tmp_path)
    run_put(cfg, tmp_path, runner, Recorder(tmp_path), _FakeLister(_make_objects(100)))
    run_get(cfg, tmp_path, runner, Recorder(tmp_path))

    timeouts = dict(seen)
    assert timeouts["warp-put"] is not None and timeouts["warp-put"] > 1.0
    assert timeouts["warp-analyze-put"] is not None and timeouts["warp-analyze-put"] > 1.0
    assert timeouts["warp-get"] is not None and timeouts["warp-get"] > 300.0
    assert timeouts["warp-analyze-get"] is not None and timeouts["warp-analyze-get"] > 300.0


def test_warp_put_manifest_sorted_no_lf_and_s3_client_budget(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    monkeypatch.setenv("AWS_ACCESS_KEY_ID", "dummy_ak")
    monkeypatch.setenv("AWS_SECRET_ACCESS_KEY", "dummy_sk")

    (tmp_path / "manifest.json").write_text('{"z": 1}', encoding="utf-8")
    script = _create_fake_warp(tmp_path)
    run_put(
        _make_config(warp_cmd=[str(script)]),
        tmp_path,
        Runner(tmp_path),
        Recorder(tmp_path),
        _FakeLister(_make_objects(100)),
    )
    raw = (tmp_path / "manifest.json").read_text(encoding="utf-8")
    assert raw == '{\n  "n_observed": 100,\n  "z": 1\n}'
    assert not raw.endswith("\n")

    # Verify Boto3S3Lister configures total_max_attempts=1 and shares deadline budget.
    import time
    from unittest.mock import MagicMock

    from rgw_tiering_bench import warp as warp_mod

    captured_configs: list[object] = []

    def _fake_client(*_args: object, **kwargs: object) -> MagicMock:
        captured_configs.append(kwargs["config"])
        m = MagicMock()
        m.list_objects_v2.return_value = {"Contents": [], "IsTruncated": False}
        return m

    import boto3

    monkeypatch.setattr(boto3, "client", _fake_client)
    lister = warp_mod.Boto3S3Lister("http://127.0.0.1:8000", "default", "ak", "sk")
    lister.list_all_objects("b", deadline=time.monotonic() + 1.0)
    cfg_used = captured_configs[-1]
    assert cfg_used.retries == {"total_max_attempts": 1}  # type: ignore[attr-defined]
    assert cfg_used.connect_timeout + cfg_used.read_timeout <= 1.01  # type: ignore[attr-defined]


def test_warp_cli_sigterm_during_final_listing_records_failed(tmp_path: Path) -> None:
    import subprocess
    import sys

    ev_root = tmp_path / "ev"
    run_dir = ev_root / "R_PUT_SIG"
    run_dir.mkdir(parents=True)
    (run_dir / "manifest.json").write_text('{"z": 1}', encoding="utf-8")

    fake_warp = tmp_path / "fake_warp.sh"
    fake_warp.write_text(
        "#!/bin/sh\n"
        'if [ "$1" = "analyze" ]; then echo "{}"; exit 0; fi\n'
        f'mkdir -p "{run_dir}/warp/put"\n'
        f'touch "{run_dir}/warp/put/warp-put.csv.zst"\n'
        "exit 0\n",
        encoding="utf-8",
    )
    fake_warp.chmod(0o755)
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
                "warp_cmd": [str(fake_warp)],
                "warp_version": "v1.6.1",
                "object_size": "4KiB",
                "object_count": 100,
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
                "docker_cmd": ["docker"],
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
    wrapper = tmp_path / "run_put_sig.py"
    wrapper.write_text(
        "import os, signal\n"
        "from rgw_tiering_bench import warp\n"
        "from rgw_tiering_bench.cli import main\n"
        "def fake_list(self, bucket, **kw):\n"
        "    os.kill(os.getpid(), signal.SIGTERM)\n"
        "    return [\n"
        "        warp.BucketObject(key=f'k{i}', storage_class='STANDARD') for i in range(100)\n"
        "    ]\n"
        "warp.Boto3S3Lister.list_all_objects = fake_list\n"
        "main()\n",
        encoding="utf-8",
    )
    env = dict(os.environ)
    env["AWS_ACCESS_KEY_ID"] = "ak"
    env["AWS_SECRET_ACCESS_KEY"] = "sk"
    env["PYTHONPATH"] = str(Path(__file__).resolve().parents[1])
    res = subprocess.run(
        [
            sys.executable,
            str(wrapper),
            "warp",
            "put",
            "--config",
            str(cfg_path),
            "--run",
            "R_PUT_SIG",
        ],
        env=env,
        capture_output=True,
        text=True,
    )
    assert res.returncode == 1, f"rc={res.returncode}, stderr={res.stderr}"
    records = read_all(run_dir / "phases.jsonl")
    assert any(r.phase == "put" and r.event == "end" and r.status == "FAILED" for r in records)
    assert not any(r.phase == "put" and r.event == "end" and r.status == "OK" for r in records)
    manifest = json.loads((run_dir / "manifest.json").read_text(encoding="utf-8"))
    assert "n_observed" not in manifest
