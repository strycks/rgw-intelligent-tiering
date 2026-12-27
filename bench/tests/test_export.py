# SPDX-License-Identifier: LGPL-2.1-or-later
"""Tests for evidence CSV export, settle summary, formatting, and atomic swap."""

from __future__ import annotations

import csv
import hashlib
import io
import json
import os
import shutil
import struct
from pathlib import Path

import pytest

from rgw_tiering_bench.cli import run_cli
from rgw_tiering_bench.export import ExportError, export_run
from rgw_tiering_bench.format_util import (
    _go_format_json_float,
    format_flatten_number,
    format_float3,
    format_float_shortest_f,
    format_rfc3339_ns,
    format_t_s,
    parse_epoch_float_ns,
)

_FIXTURES = Path(__file__).parent / "fixtures"


def _write(path: Path, content: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(content.encode("utf-8"))


def _setup_fixture(base_dir: Path) -> None:
    _write(
        base_dir / "manifest.json",
        '{"run_id":"20261008T120000Z","system":"agent","n_observed":100}\n',
    )
    _write(
        base_dir / "config" / "bench.json",
        '{"system":"agent","storage_classes":["STANDARD","COLD","GLACIER"],'
        '"target_storage_class":"GLACIER","list_interval_s":1}\n',
    )
    _write(
        base_dir / "phases.jsonl",
        '{"phase":"put","event":"start","ts":"2026-10-08T12:00:00Z"}\n'
        '{"phase":"put","event":"end","ts":"2026-10-08T12:01:00Z","status":"OK"}\n'
        '{"phase":"settle","event":"start","ts":"2026-10-08T12:01:00Z"}\n'
        '{"phase":"settle","event":"end","ts":"2026-10-08T12:02:00Z","status":"SETTLED"}\n',
    )
    _write(
        base_dir / "warp" / "put" / "listing.json",
        '{"ts_start":"2026-10-08T12:00:30Z","ts_end":"2026-10-08T12:00:32Z",'
        '"total":100,"classes":{"STANDARD":100}}\n',
    )
    _write(
        base_dir / "wait" / "settle" / "listing.jsonl",
        '{"ts_start":"2026-10-08T12:01:30Z","ts_end":"2026-10-08T12:01:32Z",'
        '"total":100,"classes":{"GLACIER":100}}\n',
    )
    _write(
        base_dir / "prometheus" / "status.json",
        '[{"id":"pool_objects","status":"OK","reason":""},'
        '{"id":"node_disk_read_bytes","status":"OK","reason":""}]\n',
    )
    _write(
        base_dir / "prometheus" / "pool_objects.json",
        '{"status":"success","data":{"resultType":"matrix","result":['
        '{"metric":{"job":"ceph","pool_id":"2"},"values":[[1791460815.123,"200"]]},'
        '{"metric":{"job":"ceph","pool_id":"1"},"values":[[1791460815.123,"100"]]}'
        "]}}",
    )
    _write(
        base_dir / "logs" / "rgw-1" / "rgw-tiering-agent.stdout.log",
        '2026-10-08T12:01:30.000000000Z {"event":"job","result":"committed","target":"GLACIER",'
        '"key_hex":"keyA","stats":{"queue":5},"tags":["t1","t2"]}\n'
        "this is a bad unparsable line without timestamp\n"
        '2026-10-08T12:01:40.000000000Z {"event":"job","result":"committed","target":"GLACIER",'
        '"key_hex":"keyB","stats":{"queue":2},"extra":"val"}\n',
    )


def _build_golden_evidence(
    base_dir: Path, run_id: str, system: str, *, include_resettle: bool
) -> None:
    _write(
        base_dir / "config" / "bench.json",
        json.dumps(
            {
                "system": system,
                "object_count": 100,
                "object_size": "64KiB",
                "storage_classes": ["STANDARD", "COLD", "GLACIER"],
                "target_storage_class": "GLACIER",
                "list_interval_s": 10,
                "day_seconds": 86400,
            }
        )
        + "\n",
    )
    _write(
        base_dir / "manifest.json",
        json.dumps(
            {
                "run_id": run_id,
                "system": system,
                "n_observed": 100,
                "day_seconds": 86400,
                "day_seconds_source": "config",
            }
        )
        + "\n",
    )
    _write(
        base_dir / "phases.jsonl",
        '{"phase":"put","event":"start","ts":"2026-10-08T12:00:00.123456789Z"}\n'
        '{"phase":"put","event":"end","ts":"2026-10-08T12:01:00.000500000Z","status":"OK"}\n'
        '{"phase":"mark","event":"note","ts":"2026-10-08T12:01:05.000000000Z",'
        '"name":"comma, \\"quote\\" & <tag>"}\n'
        '{"phase":"settle","event":"start","ts":"2026-10-08T12:01:10.000000000Z"}\n'
        '{"phase":"settle","event":"end","ts":"2026-10-08T12:02:00.000000000Z","status":"TIMEOUT"}\n'
        '{"phase":"settle","event":"start","ts":"2026-10-08T12:02:10.000000000Z"}\n'
        '{"phase":"settle","event":"end","ts":"2026-10-08T12:03:00.000000000Z","status":"SETTLED"}\n',
    )
    _write(
        base_dir / "warp" / "put" / "listing.json",
        '{"ts_start":"2026-10-08T12:00:30.125Z","ts_end":"2026-10-08T12:00:32.250Z",'
        '"total":100,"classes":{"STANDARD":100}}\n',
    )
    _write(
        base_dir / "wait" / "settle" / "listing.jsonl",
        '{"ts_start":"2026-10-08T12:01:15Z","ts_end":"2026-10-08T12:01:16Z",'
        '"total":100,"classes":{"STANDARD":90,"COLD":10}}\n'
        '{"ts_start":"2026-10-08T12:02:15.1005Z","ts_end":"2026-10-08T12:02:17.2005Z",'
        '"total":100,"classes":{"STANDARD":90,"COLD":10,"GLACIER":0}}\n'
        '{"ts_start":"2026-10-08T12:02:25.000000001Z","ts_end":"2026-10-08T12:02:28.999999999Z",'
        '"total":100,"classes":{"STANDARD":0,"COLD":80,"GLACIER":20}}\n'
        '{"ts_start":"2026-10-08T12:02:35Z","ts_end":"2026-10-08T12:02:39Z",'
        '"total":100,"classes":{"STANDARD":0,"COLD":50,"GLACIER":50}}\n'
        '{"ts_start":"2026-10-08T12:02:45Z","ts_end":"2026-10-08T12:02:50Z",'
        '"total":100,"classes":{"STANDARD":0,"COLD":0,"GLACIER":100}}\n',
    )
    if include_resettle:
        _write(
            base_dir / "wait" / "resettle" / "listing.jsonl",
            '{"ts_start":"2026-10-08T12:03:10Z","ts_end":"2026-10-08T12:03:12Z",'
            '"total":100,"classes":{"STANDARD":100}}\n',
        )
    _write(
        base_dir / "prometheus" / "status.json",
        '[{"id":"pool_objects","status":"OK","reason":""},'
        '{"id":"rgw_req","status":"SKIPPED","reason":"disabled"}]\n',
    )
    _write(
        base_dir / "prometheus" / "pool_objects.json",
        '{"status":"success","data":{"resultType":"matrix","result":['
        '{"metric":{"__name__":"ceph_pool_objects","job":"ceph","pool_id":"2"},'
        '"values":[[1791460815.123456,"200.5"],[1791460810.000,"150"]]},'
        '{"metric":{"__name__":"ceph_pool_objects","job":"ceph","pool_id":"1"},'
        '"values":[[1791460815.123456,"100"]]}'
        "]}}",
    )
    _write(
        base_dir / "prometheus" / "rgw_req.json",
        '{"status":"SKIPPED","reason":"disabled"}',
    )
    _write(base_dir / "prometheus" / "buildinfo.json", "<html>500</html>")
    _write(
        base_dir / "logs" / "rgw-1" / "rgw-tiering-agent.stdout.log",
        '2026-10-08T12:01:30.000000007Z {"event":"job","tiny":1e-8,"huge":1e22,"whole":5.0,'
        '"nested":{"b":true,"n":null,"s":"a,b\\"c<d>&e"},'
        '"arr":[1.0,1e-7,1e21,"<x>&y",null,true]}\n'
        "bad line without timestamp\n"
        '2026-10-08T12:01:30.000000007Z {"event":"job","tiny":0.00000002,'
        '"text":"line1\\rline2\\nline3","utf":"café"}\n',
    )
    _write(
        base_dir / "logs" / "rgw-2" / "rgw-tiering-ingress.stdout.log",
        "2026-10-08T12:01:40.500Z [2026-10-08T12:01:40.5Z] "
        'INGRESS_METRICS: {"events":42,"rate":0.0000005}\n',
    )
    _write(
        base_dir / "logs" / "rgw-2" / "rgw-tiering-transitiond.stdout.log",
        '2026-10-08T12:01:41.000000001Z {"event":"transition","bytes":1024,"ok":true}\n',
    )


def _hash_dir(directory: Path) -> dict[str, str]:
    result: dict[str, str] = {}
    for path in sorted(directory.rglob("*")):
        if path.is_file():
            rel = str(path.relative_to(directory))
            result[rel] = hashlib.sha256(path.read_bytes()).hexdigest()
    return result


def _read_csv(path: Path) -> list[list[str]]:
    with path.open("r", encoding="utf-8", newline="") as f:
        return list(csv.reader(f))


def test_go_float_and_epoch_golden_vectors() -> None:
    golden = json.loads((_FIXTURES / "go_export_golden.json").read_text(encoding="utf-8"))
    for vec in golden["float_vectors"]:
        val = struct.unpack("<d", struct.pack("<Q", vec["bits"]))[0]
        assert format_t_s(val) == vec["sprintf_3f"], f"sprintf_3f failed for {val!r}"
        assert format_float3(val) == vec["format_float3"], f"format_float3 failed for {val!r}"
        assert format_float_shortest_f(val) == vec["shortest_f"], f"shortest_f failed for {val!r}"
        assert format_flatten_number(val) == vec["flatten_num"], f"flatten_num failed for {val!r}"
        assert _go_format_json_float(val) == vec["json_num"], f"json_num failed for {val!r}"

    for evec in golden["epoch_vectors"]:
        val = struct.unpack("<d", struct.pack("<Q", evec["bits"]))[0]
        assert format_rfc3339_ns(parse_epoch_float_ns(val)) == evec["out"]


@pytest.mark.parametrize(
    ("run_id", "system", "include_resettle", "golden_key"),
    [
        ("RUN_AGENT_1", "agent", True, "agent_graphs"),
        ("RUN_LC_1", "lifecycle", False, "lifecycle_graphs"),
    ],
)
def test_export_matches_go_byte_for_byte(
    tmp_path: Path, run_id: str, system: str, include_resettle: bool, golden_key: str
) -> None:
    golden = json.loads((_FIXTURES / "go_export_golden.json").read_text(encoding="utf-8"))
    expected_tree: dict[str, str] = golden[golden_key]

    ev_dir = tmp_path / "evidence"
    _build_golden_evidence(ev_dir, run_id, system, include_resettle=include_resettle)
    out_dir = ev_dir / "graphs"
    export_run(ev_dir, out_dir)

    actual_files = sorted(str(p.relative_to(out_dir)) for p in out_dir.rglob("*") if p.is_file())
    assert actual_files == sorted(expected_tree.keys())
    for rel, expected_text in expected_tree.items():
        actual_bytes = (out_dir / rel).read_bytes()
        expected_bytes = expected_text.encode("utf-8")
        assert actual_bytes == expected_bytes, f"mismatch in {rel}"


def test_export_output_and_headers(tmp_path: Path) -> None:
    _setup_fixture(tmp_path)
    _write(tmp_path / "prometheus" / "buildinfo.json", '{"version":"2.45.0"}')
    _write(tmp_path / "prometheus" / "zzz.json", "not-json-content")

    out_dir = tmp_path / "graphs"
    export_run(tmp_path, out_dir)

    expected_headers = {
        "phases.csv": ["ts", "t_s", "phase", "event", "status", "name"],
        "listing.csv": ["ts_start", "ts_end", "t_s", "phase", "storage_class", "count"],
        "unparsable.csv": ["file", "line_no"],
        "prom/_status.csv": ["query_id", "status", "reason"],
        "prom/pool_objects.csv": ["ts", "t_s", "series", "value"],
    }
    for name, header in expected_headers.items():
        assert _read_csv(out_dir / name)[0] == header

    list_rows = _read_csv(out_dir / "listing.csv")[1:]
    assert any(r[3] == "put" and r[4] == "STANDARD" and r[5] == "100" for r in list_rows)
    assert any(r[3] == "put" and r[4] == "GLACIER" and r[5] == "0" for r in list_rows)
    assert any(
        r[3] == "settle" and r[2] == "90.000" and r[4] == "GLACIER" and r[5] == "100"
        for r in list_rows
    )
    assert any(r[3] == "settle" and r[4] == "COLD" and r[5] == "0" for r in list_rows)
    assert any(r[3] == "settle" and r[4] == "STANDARD" and r[5] == "0" for r in list_rows)

    prom_rows = _read_csv(out_dir / "prom" / "pool_objects.csv")
    assert prom_rows[1][1] == "15.123"
    assert ".123" in prom_rows[1][0]
    assert "pool_id=1" in prom_rows[1][2]
    assert "pool_id=2" in prom_rows[2][2]

    comp_rows = _read_csv(out_dir / "components" / "agent__rgw-1__job.csv")
    assert comp_rows[0] == [
        "ts",
        "t_s",
        "event",
        "extra",
        "key_hex",
        "result",
        "stats.queue",
        "tags",
        "target",
    ]
    assert len(comp_rows) == 3

    unp_rows = _read_csv(out_dir / "unparsable.csv")
    assert unp_rows == [["file", "line_no"], ["logs/rgw-1/rgw-tiering-agent.stdout.log", "2"]]
    assert not (out_dir / "prom" / "buildinfo.csv").exists()
    assert not (out_dir / "prom" / "zzz.csv").exists()


def test_export_byte_identical_twice(tmp_path: Path) -> None:
    _setup_fixture(tmp_path)
    out1 = tmp_path / "graphs1"
    out2 = tmp_path / "graphs2"
    export_run(tmp_path, out1)
    export_run(tmp_path, out2)
    assert _hash_dir(out1) == _hash_dir(out2)


def test_export_missing_put_start(tmp_path: Path) -> None:
    _setup_fixture(tmp_path)
    _write(
        tmp_path / "phases.jsonl",
        '{"phase":"settle","event":"start","ts":"2026-10-08T12:01:00Z"}\n',
    )
    with pytest.raises(ExportError, match="missing start event for phase 'put'"):
        export_run(tmp_path, tmp_path / "graphs")


def test_export_corrupt_listing_line_reports_file_and_line(tmp_path: Path) -> None:
    _setup_fixture(tmp_path)
    _write(
        tmp_path / "wait" / "settle" / "listing.jsonl",
        '{"ts_start":"2026-10-08T12:01:30Z","ts_end":"2026-10-08T12:01:32Z",'
        '"total":100,"classes":{"GLACIER":100}}\n'
        "corrupt json line here\n",
    )
    with pytest.raises(ExportError, match=r"listing\.jsonl:2"):
        export_run(tmp_path, tmp_path / "graphs")


def test_export_large_log_line(tmp_path: Path) -> None:
    _setup_fixture(tmp_path)
    large_val = "X" * (70 * 1024)
    _write(
        tmp_path / "logs" / "rgw-1" / "rgw-tiering-agent.stdout.log",
        f'2026-10-08T12:01:50.000000000Z {{"event":"job","result":"ok","big":"{large_val}"}}\n',
    )
    out_dir = tmp_path / "graphs"
    export_run(tmp_path, out_dir)
    content = (out_dir / "components" / "agent__rgw-1__job.csv").read_text(encoding="utf-8")
    assert large_val in content


def test_export_unwritable_output_dir(tmp_path: Path) -> None:
    if os.geteuid() == 0:
        pytest.skip("running as root bypasses directory permissions")
    _setup_fixture(tmp_path)
    unwritable = tmp_path / "unwritable"
    unwritable.mkdir()
    unwritable.chmod(0o555)
    try:
        with pytest.raises(ExportError):
            export_run(tmp_path, unwritable / "sub")
    finally:
        unwritable.chmod(0o755)


def test_export_missing_optional_inputs_documented_in_schema(tmp_path: Path) -> None:
    _setup_fixture(tmp_path)
    out_dir = tmp_path / "graphs"
    export_run(tmp_path, out_dir)
    schema = (out_dir / "SCHEMA.md").read_text(encoding="utf-8")
    assert "MISSING: wait/resettle/listing.jsonl" in schema

    (tmp_path / "warp" / "put" / "listing.json").unlink()
    export_run(tmp_path, out_dir)
    schema = (out_dir / "SCHEMA.md").read_text(encoding="utf-8")
    assert "MISSING: warp/put/listing.json" in schema


def test_export_dir_instead_of_json_files_fails(tmp_path: Path) -> None:
    _setup_fixture(tmp_path)
    put_listing = tmp_path / "warp" / "put" / "listing.json"
    put_listing.unlink()
    put_listing.mkdir()
    with pytest.raises(ExportError, match=r"warp/put/listing\.json"):
        export_run(tmp_path, tmp_path / "graphs")

    _setup_fixture(tmp_path / "ev2")
    status = tmp_path / "ev2" / "prometheus" / "status.json"
    status.unlink()
    status.mkdir()
    with pytest.raises(ExportError, match=r"prometheus/status\.json"):
        export_run(tmp_path / "ev2", tmp_path / "graphs2")


def test_export_requires_config_bench_json_no_root_fallback(tmp_path: Path) -> None:
    _setup_fixture(tmp_path)
    shutil.rmtree(tmp_path / "config")
    _write(tmp_path / "bench.json", '{"storage_classes":["STANDARD","COLD","GLACIER"]}\n')
    with pytest.raises(ExportError, match=r"config/bench\.json"):
        export_run(tmp_path, tmp_path / "graphs")


def test_export_removes_stale_prom_and_component_files(tmp_path: Path) -> None:
    _setup_fixture(tmp_path)
    out_dir = tmp_path / "graphs"
    export_run(tmp_path, out_dir)
    assert (out_dir / "prom" / "pool_objects.csv").exists()
    assert (out_dir / "components" / "agent__rgw-1__job.csv").exists()

    _write(
        tmp_path / "prometheus" / "pool_objects.json",
        '{"status":"SKIPPED","reason":"query skipped"}\n',
    )
    _write(
        tmp_path / "logs" / "rgw-1" / "rgw-tiering-agent.stdout.log",
        '2026-10-08T12:01:30.000000000Z {"event":"other","result":"committed"}\n',
    )
    export_run(tmp_path, out_dir)
    assert not (out_dir / "prom" / "pool_objects.csv").exists()
    assert not (out_dir / "components" / "agent__rgw-1__job.csv").exists()
    assert (out_dir / "components" / "agent__rgw-1__other.csv").exists()


def test_export_error_midway_preserves_old_output(tmp_path: Path) -> None:
    _setup_fixture(tmp_path)
    out_dir = tmp_path / "graphs"
    export_run(tmp_path, out_dir)
    before = _hash_dir(out_dir)

    _write(tmp_path / "wait" / "settle" / "listing.jsonl", "corrupt-json\n")
    with pytest.raises(ExportError):
        export_run(tmp_path, out_dir)

    assert _hash_dir(out_dir) == before
    assert not any(".tmp-" in p.name for p in tmp_path.iterdir())


def test_export_buildinfo_html_500_and_mode_0111_prom_dir(tmp_path: Path) -> None:
    _setup_fixture(tmp_path)
    _write(
        tmp_path / "prometheus" / "buildinfo.json",
        "<html><body>500 Internal Server Error</body></html>",
    )
    out_dir = tmp_path / "graphs"
    export_run(tmp_path, out_dir)
    assert (out_dir / "prom" / "pool_objects.csv").exists()

    if os.geteuid() == 0:
        pytest.skip("running as root bypasses mode 0111")
    prom_dir = tmp_path / "prometheus"
    prom_dir.chmod(0o111)
    try:
        out_dir2 = tmp_path / "graphs2"
        export_run(tmp_path, out_dir2)
        assert (out_dir2 / "prom" / "pool_objects.csv").exists()
    finally:
        prom_dir.chmod(0o755)


def test_export_atomic_swap_error_paths(tmp_path: Path) -> None:
    _setup_fixture(tmp_path)
    out_dir = tmp_path / "graphs"
    export_run(tmp_path, out_dir)
    before = _hash_dir(out_dir)

    def fail_backup_rename(src: str, dst: str) -> None:
        if src == str(out_dir) and ".old-" in dst:
            raise OSError("injected rename backup error")
        os.rename(src, dst)

    with pytest.raises(ExportError, match="failed to rename"):
        export_run(tmp_path, out_dir, rename_fn=fail_backup_rename)
    assert _hash_dir(out_dir) == before
    assert not any(".tmp-" in p.name for p in tmp_path.iterdir())

    def fail_publish_rename(src: str, dst: str) -> None:
        if ".tmp-" in src and dst == str(out_dir):
            raise OSError("injected publish rename error")
        os.rename(src, dst)

    with pytest.raises(ExportError, match="failed to publish"):
        export_run(tmp_path, out_dir, rename_fn=fail_publish_rename)
    assert _hash_dir(out_dir) == before
    assert not any(".tmp-" in p.name for p in tmp_path.iterdir())

    def fail_publish_and_restore(src: str, dst: str) -> None:
        if ".tmp-" in src and dst == str(out_dir):
            raise OSError("injected publish error")
        if ".old-" in src and dst == str(out_dir):
            raise OSError("injected restore error")
        os.rename(src, dst)

    with pytest.raises(ExportError) as exc_info:
        export_run(tmp_path, out_dir, rename_fn=fail_publish_and_restore)
    assert ".old-" in str(exc_info.value)
    assert ".tmp-" in str(exc_info.value)
    assert any(".old-" in p.name for p in tmp_path.iterdir())
    assert any(".tmp-" in p.name for p in tmp_path.iterdir())


def test_export_swap_clean_tmp_and_post_commit_old_cleanup(tmp_path: Path) -> None:
    _setup_fixture(tmp_path)
    out_dir = tmp_path / "graphs"
    export_run(tmp_path, out_dir)
    before = _hash_dir(out_dir)

    _write(tmp_path / "wait" / "settle" / "listing.jsonl", "corrupt-json\n")
    calls = 0

    def fail_second_tmp_rm(path: str) -> None:
        nonlocal calls
        if ".tmp-" in path:
            calls += 1
            if calls > 1:
                raise OSError("injected remove tmp error")
        if Path(path).exists():
            shutil.rmtree(path)

    with pytest.raises(ExportError, match="failed to remove tmp directory"):
        export_run(tmp_path, out_dir, remove_all_fn=fail_second_tmp_rm)
    assert _hash_dir(out_dir) == before

    # Restore valid listing and test post-commit .old- removal failure warns and succeeds.
    _setup_fixture(tmp_path)
    stderr = io.StringIO()

    def fail_old_rm(path: str) -> None:
        if ".old-" in path:
            raise OSError("injected remove old error")
        if Path(path).exists():
            shutil.rmtree(path)

    export_run(tmp_path, out_dir, remove_all_fn=fail_old_rm, stderr=stderr)
    assert stderr.getvalue().startswith("warning: failed to remove")
    assert ".old-" in stderr.getvalue()


def test_export_empty_logs(tmp_path: Path) -> None:
    _setup_fixture(tmp_path)
    shutil.rmtree(tmp_path / "logs")
    (tmp_path / "logs").mkdir()
    out_dir = tmp_path / "graphs"
    export_run(tmp_path, out_dir)
    assert not (out_dir / "components").exists()
    assert (out_dir / "unparsable.csv").read_bytes() == b"file,line_no\n"


@pytest.mark.parametrize(
    ("cfg_json", "manifest_json", "expected_field", "expected_path"),
    [
        (
            '{"system":"agent","target_storage_class":"GLACIER","list_interval_s":1}\n',
            None,
            "storage_classes",
            "config/bench.json",
        ),
        (
            '{"system":"agent","storage_classes":["STANDARD","COLD","GLACIER"],"list_interval_s":1}\n',
            None,
            "target_storage_class",
            "config/bench.json",
        ),
        (
            '{"system":"agent","storage_classes":["STANDARD","COLD","GLACIER"],'
            '"target_storage_class":"GLACIER"}\n',
            None,
            "list_interval_s",
            "config/bench.json",
        ),
        (
            None,
            '{"system":"agent","n_observed":100}\n',
            "run_id",
            "manifest.json",
        ),
        (
            None,
            '{"run_id":"20261008T120000Z","system":"agent"}\n',
            "n_observed",
            "manifest.json",
        ),
        (
            '{"system":"agent","storage_classes":["STANDARD","COLD","GLACIER"],'
            '"target_storage_class":"GLACIER","list_interval_s":"10"}\n',
            None,
            "list_interval_s",
            "config/bench.json",
        ),
        (
            None,
            '{"run_id":"20261008T120000Z","system":"agent","n_observed":0}\n',
            "n_observed",
            "manifest.json",
        ),
    ],
)
def test_export_metadata_validation(
    tmp_path: Path,
    cfg_json: str | None,
    manifest_json: str | None,
    expected_field: str,
    expected_path: str,
) -> None:
    _setup_fixture(tmp_path)
    if cfg_json is not None:
        _write(tmp_path / "config" / "bench.json", cfg_json)
    if manifest_json is not None:
        _write(tmp_path / "manifest.json", manifest_json)

    nonexistent = tmp_path / "nonexistent-out"
    with pytest.raises(ExportError) as exc_info:
        export_run(tmp_path, nonexistent)
    assert expected_field in str(exc_info.value)
    assert expected_path in str(exc_info.value)
    assert not nonexistent.exists()

    existing = tmp_path / "existing-out"
    _write(existing / "dummy.txt", "precious-data")
    before = _hash_dir(existing)
    with pytest.raises(ExportError):
        export_run(tmp_path, existing)
    assert _hash_dir(existing) == before


def test_export_missing_system_defaults_unknown(tmp_path: Path) -> None:
    _setup_fixture(tmp_path)
    _write(tmp_path / "manifest.json", '{"run_id":"RUN_SYS_OPT","n_observed":100}\n')
    out_dir = tmp_path / "graphs"
    export_run(tmp_path, out_dir)
    rows = _read_csv(out_dir / "settle_summary.csv")
    assert rows[1][1] == "unknown"


def test_settle_summary_hand_calculated(tmp_path: Path) -> None:
    _write(tmp_path / "manifest.json", '{"run_id":"RUN_UL11","system":"agent","n_observed":100}')
    _write(
        tmp_path / "config" / "bench.json",
        '{"system":"agent","storage_classes":["STANDARD","COLD","GLACIER"],'
        '"target_storage_class":"GLACIER","list_interval_s":10}',
    )
    _write(
        tmp_path / "phases.jsonl",
        '{"phase":"put","event":"start","ts":"2026-10-08T11:59:00Z"}\n'
        '{"phase":"put","event":"end","ts":"2026-10-08T12:00:00Z","status":"OK"}\n'
        '{"phase":"settle","event":"start","ts":"2026-10-08T12:00:10Z"}\n'
        '{"phase":"settle","event":"end","ts":"2026-10-08T12:02:00Z","status":"SETTLED"}\n',
    )
    (tmp_path / "logs").mkdir()
    _write(
        tmp_path / "wait" / "settle" / "listing.jsonl",
        '{"ts_start":"2026-10-08T12:00:20Z","ts_end":"2026-10-08T12:00:22Z",'
        '"classes":{"STANDARD":90,"COLD":10,"GLACIER":0}}\n'
        '{"ts_start":"2026-10-08T12:00:30Z","ts_end":"2026-10-08T12:00:33Z",'
        '"classes":{"STANDARD":0,"COLD":80,"GLACIER":20}}\n'
        '{"ts_start":"2026-10-08T12:00:40Z","ts_end":"2026-10-08T12:00:44Z",'
        '"classes":{"STANDARD":0,"COLD":50,"GLACIER":50}}\n'
        '{"ts_start":"2026-10-08T12:00:50Z","ts_end":"2026-10-08T12:00:55Z",'
        '"classes":{"STANDARD":0,"COLD":0,"GLACIER":100}}\n',
    )
    out_dir = tmp_path / "graphs"
    export_run(tmp_path, out_dir)
    rows = _read_csv(out_dir / "settle_summary.csv")
    assert rows == [
        [
            "run_id",
            "system",
            "n_observed",
            "list_interval_s",
            "storage_class",
            "first_lo_s",
            "first_hi_s",
            "all_lo_s",
            "all_hi_s",
            "ramp_min_s",
            "ramp_max_s",
            "rate_min_obj_s",
            "rate_max_obj_s",
            "settle_status",
        ],
        [
            "RUN_UL11",
            "agent",
            "100",
            "10",
            "COLD",
            "0.000",
            "22.000",
            "20.000",
            "33.000",
            "0.000",
            "33.000",
            "3.030",
            "",
            "SETTLED",
        ],
        [
            "RUN_UL11",
            "agent",
            "100",
            "10",
            "GLACIER",
            "20.000",
            "33.000",
            "40.000",
            "55.000",
            "7.000",
            "35.000",
            "2.857",
            "14.286",
            "SETTLED",
        ],
    ]


def test_settle_summary_edge_cases(tmp_path: Path) -> None:
    def _base(d: Path, phases: str, listing: str) -> None:
        _write(d / "manifest.json", '{"run_id":"R1","system":"agent","n_observed":100}')
        _write(
            d / "config" / "bench.json",
            '{"system":"agent","storage_classes":["STANDARD","COLD"],'
            '"target_storage_class":"COLD","list_interval_s":10}',
        )
        _write(d / "phases.jsonl", phases)
        (d / "logs").mkdir(parents=True, exist_ok=True)
        _write(d / "wait" / "settle" / "listing.jsonl", listing)

    # 1. Two settle phases -> uses last
    d1 = tmp_path / "case1"
    _base(
        d1,
        '{"phase":"put","event":"start","ts":"2026-10-08T11:59:00Z"}\n'
        '{"phase":"put","event":"end","ts":"2026-10-08T12:00:00Z","status":"OK"}\n'
        '{"phase":"settle","event":"start","ts":"2026-10-08T12:00:10Z"}\n'
        '{"phase":"settle","event":"end","ts":"2026-10-08T12:00:20Z","status":"TIMEOUT"}\n'
        '{"phase":"settle","event":"start","ts":"2026-10-08T12:00:30Z"}\n'
        '{"phase":"settle","event":"end","ts":"2026-10-08T12:00:50Z","status":"SETTLED"}\n',
        '{"ts_start":"2026-10-08T12:00:15Z","ts_end":"2026-10-08T12:00:16Z",'
        '"classes":{"STANDARD":95,"COLD":5}}\n'
        '{"ts_start":"2026-10-08T12:00:35Z","ts_end":"2026-10-08T12:00:36Z",'
        '"classes":{"STANDARD":0,"COLD":100}}\n',
    )
    export_run(d1, d1 / "graphs")
    row = _read_csv(d1 / "graphs" / "settle_summary.csv")[1]
    assert (row[5], row[6], row[13]) == ("0.000", "36.000", "SETTLED")

    # 2. Unknown storage class fails
    d2 = tmp_path / "case2"
    _base(
        d2,
        '{"phase":"put","event":"start","ts":"2026-10-08T11:59:00Z"}\n'
        '{"phase":"put","event":"end","ts":"2026-10-08T12:00:00Z","status":"OK"}\n'
        '{"phase":"settle","event":"start","ts":"2026-10-08T12:00:10Z"}\n'
        '{"phase":"settle","event":"end","ts":"2026-10-08T12:00:20Z","status":"SETTLED"}\n',
        '{"ts_start":"2026-10-08T12:00:15Z","ts_end":"2026-10-08T12:00:16Z",'
        '"classes":{"STANDARD":95,"ALIEN_CLASS":5}}\n',
    )
    with pytest.raises(ExportError, match="ALIEN_CLASS"):
        export_run(d2, d2 / "graphs")

    # 3. Missing OK put end fails
    d3 = tmp_path / "case3"
    _base(
        d3,
        '{"phase":"put","event":"start","ts":"2026-10-08T11:59:00Z"}\n'
        '{"phase":"put","event":"end","ts":"2026-10-08T12:00:00Z","status":"FAILED"}\n'
        '{"phase":"settle","event":"start","ts":"2026-10-08T12:00:10Z"}\n',
        '{"ts_start":"2026-10-08T12:00:15Z","ts_end":"2026-10-08T12:00:16Z",'
        '"classes":{"STANDARD":95,"COLD":5}}\n',
    )
    with pytest.raises(ExportError, match="missing OK end event"):
        export_run(d3, d3 / "graphs")

    # 4. Settle without end records NO_END
    d4 = tmp_path / "case4"
    _base(
        d4,
        '{"phase":"put","event":"start","ts":"2026-10-08T11:59:00Z"}\n'
        '{"phase":"put","event":"end","ts":"2026-10-08T12:00:00Z","status":"OK"}\n'
        '{"phase":"settle","event":"start","ts":"2026-10-08T12:00:10Z"}\n',
        '{"ts_start":"2026-10-08T12:00:15Z","ts_end":"2026-10-08T12:00:16Z",'
        '"classes":{"STANDARD":0,"COLD":100}}\n',
    )
    export_run(d4, d4 / "graphs")
    assert _read_csv(d4 / "graphs" / "settle_summary.csv")[1][13] == "NO_END"


def test_export_cli(tmp_path: Path) -> None:
    _setup_fixture(tmp_path)
    out = io.StringIO()
    err = io.StringIO()
    assert run_cli(["export"], stdout=out, stderr=err) == 2
    assert run_cli(["export", "--evidence", str(tmp_path)], stdout=out, stderr=err) == 0
    assert (tmp_path / "graphs" / "settle_summary.csv").exists()


def test_export_logs_walk_error_preserves_old_graphs(tmp_path: Path) -> None:
    if os.geteuid() == 0:
        pytest.skip("running as root bypasses directory permissions")
    _setup_fixture(tmp_path)
    out_dir = tmp_path / "graphs"
    export_run(tmp_path, out_dir)
    before = _hash_dir(out_dir)

    ag_dir = tmp_path / "logs" / "rgw-1"
    ag_dir.chmod(0o000)
    try:
        with pytest.raises(ExportError):
            export_run(tmp_path, out_dir)
    finally:
        ag_dir.chmod(0o755)
    assert _hash_dir(out_dir) == before


def test_export_missing_put_start_ts_and_missing_listing_ts_end(tmp_path: Path) -> None:
    _setup_fixture(tmp_path)
    _write(
        tmp_path / "phases.jsonl",
        '{"phase":"put","event":"start"}\n'
        '{"phase":"put","event":"end","ts":"2026-10-08T12:01:00Z","status":"OK"}\n',
    )
    with pytest.raises(ExportError, match="missing start event for phase 'put'"):
        export_run(tmp_path, tmp_path / "graphs_bad")
    assert not (tmp_path / "graphs_bad").exists()

    _setup_fixture(tmp_path)
    _write(
        tmp_path / "warp" / "put" / "listing.json",
        '{"ts_start":"2026-10-08T12:00:30Z","total":100,"classes":{"STANDARD":100}}\n',
    )
    out_dir = tmp_path / "graphs_ok"
    export_run(tmp_path, out_dir)
    put_rows = [r for r in _read_csv(out_dir / "listing.csv")[1:] if r[3] == "put"]
    assert put_rows
    assert all(r[1] == "0001-01-01T00:00:00Z" for r in put_rows)


def test_export_quotes_leading_space_and_sorts_json_array_keys(tmp_path: Path) -> None:
    _setup_fixture(tmp_path)
    _write(
        tmp_path / "logs" / "rgw-1" / "rgw-tiering-agent.stdout.log",
        '2026-10-08T12:01:30Z {"event":"job","a":" test","arr":[{"z":1,"a":2}]}\n',
    )
    out_dir = tmp_path / "graphs"
    export_run(tmp_path, out_dir)
    content = (out_dir / "components" / "agent__rgw-1__job.csv").read_text(encoding="utf-8")
    assert '" test"' in content
    assert '"[{""a"":2,""z"":1}]"' in content


def test_export_rejects_collect_incomplete_marker(tmp_path: Path) -> None:
    # collect.incomplete MUST be rejected before any other check (even on an empty dir).
    empty_dir = tmp_path / "empty_incomplete"
    empty_dir.mkdir()
    (empty_dir / "collect.incomplete").write_text("", encoding="utf-8")
    with pytest.raises(ExportError, match=r"collect\.incomplete"):
        export_run(empty_dir, tmp_path / "graphs_empty")

    # Go evidence with post/ and no collect_errors.json stays readable.
    _setup_fixture(tmp_path)
    (tmp_path / "post").mkdir()
    (tmp_path / "post" / "containers_check.json").write_text("[]", encoding="utf-8")
    out_dir = tmp_path / "graphs_go_compat"
    export_run(tmp_path, out_dir)
    assert (out_dir / "settle_summary.csv").is_file()

    # Adding collect.incomplete blocks export and leaves existing graphs untouched.
    (tmp_path / "collect.incomplete").write_text("", encoding="utf-8")
    with pytest.raises(ExportError, match=r"collect\.incomplete"):
        export_run(tmp_path, out_dir)


def test_export_checks_stop_event_between_steps(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    import threading

    from rgw_tiering_bench import export as export_mod

    _setup_fixture(tmp_path)
    stop = threading.Event()
    called = {"listing": 0}
    real_phases = export_mod._export_phases
    real_listing = export_mod._export_listing

    def _phases_and_stop(*args: object, **kwargs: object) -> None:
        real_phases(*args, **kwargs)  # type: ignore[arg-type]
        stop.set()

    def _spy_listing(*args: object, **kwargs: object) -> tuple[bool, bool, bool]:
        called["listing"] += 1
        return real_listing(*args, **kwargs)  # type: ignore[arg-type]

    monkeypatch.setattr(export_mod, "_export_phases", _phases_and_stop)
    monkeypatch.setattr(export_mod, "_export_listing", _spy_listing)
    with pytest.raises(ExportError, match="interrupted"):
        export_run(tmp_path, tmp_path / "graphs_stopped", stop_event=stop)
    assert called["listing"] == 0
    assert not (tmp_path / "graphs_stopped").exists()


def test_mark_cli_checks_stop_event_and_main_catches_keyboard_interrupt(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    import subprocess
    import sys

    from rgw_tiering_bench import cli as cli_mod

    cfg_path = tmp_path / "bench.json"
    cfg_path.write_text(
        json.dumps(
            {
                "system": "agent",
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
    wrapper = tmp_path / "run_mark_sig.py"
    wrapper.write_text(
        "import os, signal\n"
        "from rgw_tiering_bench import cli\n"
        "orig = cli.load_config\n"
        "def hooked(path):\n"
        "    os.kill(os.getpid(), signal.SIGTERM)\n"
        "    return orig(path)\n"
        "cli.load_config = hooked\n"
        "cli.main()\n",
        encoding="utf-8",
    )
    env = dict(os.environ)
    env["PYTHONPATH"] = str(Path(__file__).resolve().parents[1])
    res = subprocess.run(
        [
            sys.executable,
            str(wrapper),
            "mark",
            "--config",
            str(cfg_path),
            "--run",
            "R_MARK",
            "--name",
            "late",
        ],
        env=env,
        capture_output=True,
        text=True,
    )
    assert res.returncode == 1, f"rc={res.returncode}, stderr={res.stderr}"
    assert not (tmp_path / "ev" / "R_MARK" / "phases.jsonl").exists()

    # Last-net KeyboardInterrupt handler in main() exits 1 with no traceback.
    def _raise_ki(_args: object) -> int:
        raise KeyboardInterrupt

    monkeypatch.setattr(cli_mod, "run_cli", _raise_ki)
    with pytest.raises(SystemExit) as exc_info:
        cli_mod.main()
    assert exc_info.value.code == 1
