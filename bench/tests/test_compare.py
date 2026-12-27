# SPDX-License-Identifier: LGPL-2.1-or-later
"""Tests for dual-run evidence comparison, validation, exit codes, and atomic publish."""

from __future__ import annotations

import csv
import io
import json
import os
import shutil
from collections.abc import Callable
from pathlib import Path

import pytest

from rgw_tiering_bench.cli import run_cli
from rgw_tiering_bench.compare import run_compare

_FIXTURES = Path(__file__).parent / "fixtures"


def _setup_evidence(base_dir: Path, run_id: str, system: str, count: int, day_seconds: int) -> None:
    (base_dir / "config").mkdir(parents=True, exist_ok=True)
    cfg = {
        "system": system,
        "object_count": count,
        "object_size": "64KiB",
        "storage_classes": ["STANDARD", "COLD", "GLACIER"],
        "target_storage_class": "GLACIER",
        "list_interval_s": 10,
    }
    (base_dir / "config" / "bench.json").write_text(json.dumps(cfg) + "\n", encoding="utf-8")
    manifest = {
        "run_id": run_id,
        "system": system,
        "day_seconds": day_seconds,
        "day_seconds_source": "config",
    }
    (base_dir / "manifest.json").write_text(json.dumps(manifest) + "\n", encoding="utf-8")
    (base_dir / "graphs").mkdir(parents=True, exist_ok=True)
    summary_csv = (
        "run_id,system,n_observed,list_interval_s,storage_class,first_lo_s,first_hi_s,"
        "all_lo_s,all_hi_s,ramp_min_s,ramp_max_s,rate_min_obj_s,rate_max_obj_s,settle_status\n"
        f"{run_id},{system},100,10,COLD,0.000,20.000,10.000,30.000,0.000,30.000,3.333,,SETTLED\n"
        f"{run_id},{system},100,10,GLACIER,10.000,30.000,20.000,50.000,0.000,40.000,2.500,,SETTLED\n"
    )
    (base_dir / "graphs" / "settle_summary.csv").write_bytes(summary_csv.encode("utf-8"))


def test_compare_matches_go_byte_for_byte(tmp_path: Path) -> None:
    golden = json.loads((_FIXTURES / "go_compare_golden.json").read_text(encoding="utf-8"))
    dir_a = tmp_path / "ev_agent"
    dir_b = tmp_path / "ev_lifecycle"
    out_dir = tmp_path / "compare_out"

    _setup_evidence(dir_a, "RUN_AGENT_1", "agent", 100, 86400)
    _setup_evidence(dir_b, "RUN_LC_1", "lifecycle", 100, 86400)
    # Use the exact settle_summary rows embedded in Go's compare.csv golden output.
    go_rows = golden["compare_csv"].splitlines(keepends=True)
    header = go_rows[0]
    (dir_a / "graphs" / "settle_summary.csv").write_bytes(
        (header + "".join(go_rows[1:3])).encode("utf-8")
    )
    (dir_b / "graphs" / "settle_summary.csv").write_bytes(
        (header + "".join(go_rows[3:5])).encode("utf-8")
    )

    code, err = run_compare([str(dir_a), str(dir_b)], str(out_dir))
    assert code == 0
    assert err is None
    assert (out_dir / "compare.csv").read_bytes() == golden["compare_csv"].encode("utf-8")
    expected_json = (
        golden["compare_json"].replace("<EV_A>", str(dir_a)).replace("<EV_B>", str(dir_b))
    )
    assert (out_dir / "compare.json").read_bytes() == expected_json.encode("utf-8")


def test_compare_matching_evidences(tmp_path: Path) -> None:
    dir_a = tmp_path / "run_a"
    dir_b = tmp_path / "run_b"
    out_dir = tmp_path / "compare_out"
    _setup_evidence(dir_a, "RUN_A", "agent", 100, 86400)
    _setup_evidence(dir_b, "RUN_B", "lifecycle", 100, 86400)

    code, err = run_compare([str(dir_a), str(dir_b)], str(out_dir))
    assert (code, err) == (0, None)

    with (out_dir / "compare.csv").open("r", encoding="utf-8", newline="") as f:
        rows = list(csv.reader(f))
    assert len(rows) == 5
    assert [r[0] for r in rows[1:]] == ["RUN_A", "RUN_A", "RUN_B", "RUN_B"]

    data = json.loads((out_dir / "compare.json").read_text(encoding="utf-8"))
    assert [r["run_id"] for r in data["runs"]] == ["RUN_A", "RUN_B"]
    assert data["checked_fields"]["target_storage_class"] == "GLACIER"


def test_compare_mismatched_fields_exit_1_no_out(tmp_path: Path) -> None:
    dir_a = tmp_path / "run_a"
    dir_b = tmp_path / "run_b"
    out_dir = tmp_path / "compare_out"
    _setup_evidence(dir_a, "RUN_A", "agent", 100, 86400)
    _setup_evidence(dir_b, "RUN_B", "lifecycle", 200, 3600)

    code, err = run_compare([str(dir_a), str(dir_b)], str(out_dir))
    assert code == 1
    assert err is not None
    assert "object_count: run A=100, run B=200" in err
    assert "day_seconds: run A=86400, run B=3600" in err
    assert not out_dir.exists()


def test_compare_exit_code_2_cases(tmp_path: Path) -> None:
    dir_a = tmp_path / "run_a"
    dir_b = tmp_path / "run_b"
    out_dir = tmp_path / "compare_out"
    _setup_evidence(dir_a, "RUN_A", "agent", 100, 86400)
    _setup_evidence(dir_b, "RUN_B", "lifecycle", 100, 86400)

    # Single evidence dir -> exit 2
    code, err = run_compare([str(dir_a)], str(out_dir))
    assert code == 2 and err is not None

    # Empty --out -> exit 2
    code, err = run_compare([str(dir_a), str(dir_b)], "  ")
    assert code == 2 and err is not None

    # Non-empty --out -> exit 2
    out_dir.mkdir()
    (out_dir / "existing.txt").write_text("data", encoding="utf-8")
    code, err = run_compare([str(dir_a), str(dir_b)], str(out_dir))
    assert code == 2 and err is not None

    # --out is a file -> exit 2
    out_file = tmp_path / "out_file"
    out_file.write_text("x", encoding="utf-8")
    code, err = run_compare([str(dir_a), str(dir_b)], str(out_file))
    assert code == 2 and err is not None

    # Missing settle_summary.csv -> exit 2
    (dir_b / "graphs" / "settle_summary.csv").unlink()
    code, err = run_compare([str(dir_a), str(dir_b)], str(tmp_path / "fresh_out"))
    assert code == 2 and err is not None


@pytest.mark.parametrize(
    ("name", "mutate_a", "mutate_b", "expected_field", "expected_paths"),
    [
        (
            "missing_object_count_a",
            lambda d: (d / "config" / "bench.json").write_text(
                '{"system":"agent","object_size":"64KiB",'
                '"storage_classes":["STANDARD","COLD","GLACIER"],'
                '"target_storage_class":"GLACIER","list_interval_s":10}\n',
                encoding="utf-8",
            ),
            None,
            "object_count",
            ["run_a/config/bench.json"],
        ),
        (
            "missing_object_size_a",
            lambda d: (d / "config" / "bench.json").write_text(
                '{"system":"agent","object_count":100,'
                '"storage_classes":["STANDARD","COLD","GLACIER"],'
                '"target_storage_class":"GLACIER","list_interval_s":10}\n',
                encoding="utf-8",
            ),
            None,
            "object_size",
            ["run_a/config/bench.json"],
        ),
        (
            "missing_storage_classes_a",
            lambda d: (d / "config" / "bench.json").write_text(
                '{"system":"agent","object_count":100,"object_size":"64KiB",'
                '"target_storage_class":"GLACIER","list_interval_s":10}\n',
                encoding="utf-8",
            ),
            None,
            "storage_classes",
            ["run_a/config/bench.json"],
        ),
        (
            "missing_target_storage_class_a",
            lambda d: (d / "config" / "bench.json").write_text(
                '{"system":"agent","object_count":100,"object_size":"64KiB",'
                '"storage_classes":["STANDARD","COLD","GLACIER"],"list_interval_s":10}\n',
                encoding="utf-8",
            ),
            None,
            "target_storage_class",
            ["run_a/config/bench.json"],
        ),
        (
            "missing_list_interval_s_a",
            lambda d: (d / "config" / "bench.json").write_text(
                '{"system":"agent","object_count":100,"object_size":"64KiB",'
                '"storage_classes":["STANDARD","COLD","GLACIER"],'
                '"target_storage_class":"GLACIER"}\n',
                encoding="utf-8",
            ),
            None,
            "list_interval_s",
            ["run_a/config/bench.json"],
        ),
        (
            "missing_run_id_a",
            lambda d: (d / "manifest.json").write_text(
                '{"system":"agent","day_seconds":86400,"day_seconds_source":"config"}\n',
                encoding="utf-8",
            ),
            None,
            "run_id",
            ["run_a/manifest.json"],
        ),
        (
            "missing_day_seconds_a",
            lambda d: (d / "manifest.json").write_text(
                '{"run_id":"RUN_A","system":"agent","day_seconds_source":"config"}\n',
                encoding="utf-8",
            ),
            None,
            "day_seconds",
            ["run_a/manifest.json"],
        ),
        (
            "missing_object_count_both",
            lambda d: (d / "config" / "bench.json").write_text(
                '{"system":"agent","object_size":"64KiB",'
                '"storage_classes":["STANDARD","COLD","GLACIER"],'
                '"target_storage_class":"GLACIER","list_interval_s":10}\n',
                encoding="utf-8",
            ),
            lambda d: (d / "config" / "bench.json").write_text(
                '{"system":"lifecycle","object_size":"64KiB",'
                '"storage_classes":["STANDARD","COLD","GLACIER"],'
                '"target_storage_class":"GLACIER","list_interval_s":10}\n',
                encoding="utf-8",
            ),
            "object_count",
            ["run_a/config/bench.json", "run_b/config/bench.json"],
        ),
        (
            "corrupt_json_config",
            lambda d: (d / "config" / "bench.json").write_text("{corrupt-json", encoding="utf-8"),
            None,
            "failed to parse",
            ["run_a/config/bench.json"],
        ),
        (
            "settle_summary_only_header",
            lambda d: (d / "graphs" / "settle_summary.csv").write_text(
                "run_id,system,n_observed\n", encoding="utf-8"
            ),
            None,
            "must have header and at least 1 data row",
            ["run_a/graphs/settle_summary.csv"],
        ),
    ],
)
def test_compare_metadata_validation(
    tmp_path: Path,
    name: str,
    mutate_a: Callable[[Path], object] | None,
    mutate_b: Callable[[Path], object] | None,
    expected_field: str,
    expected_paths: list[str],
) -> None:
    del name
    dir_a = tmp_path / "run_a"
    dir_b = tmp_path / "run_b"
    out_dir = tmp_path / "compare_out"
    _setup_evidence(dir_a, "RUN_A", "agent", 100, 86400)
    _setup_evidence(dir_b, "RUN_B", "lifecycle", 100, 86400)
    if mutate_a is not None:
        mutate_a(dir_a)
    if mutate_b is not None:
        mutate_b(dir_b)

    code, err = run_compare([str(dir_a), str(dir_b)], str(out_dir))
    assert code == 1
    assert err is not None
    assert expected_field in err
    for p in expected_paths:
        assert p in err
    assert not out_dir.exists()


def test_compare_missing_day_seconds_source_defaults_unknown(tmp_path: Path) -> None:
    dir_a = tmp_path / "run_a"
    dir_b = tmp_path / "run_b"
    out_dir = tmp_path / "compare_out"
    _setup_evidence(dir_a, "RUN_A", "agent", 100, 86400)
    _setup_evidence(dir_b, "RUN_B", "lifecycle", 100, 86400)
    (dir_a / "manifest.json").write_text(
        '{"run_id":"RUN_A","system":"agent","day_seconds":86400}\n', encoding="utf-8"
    )
    (dir_b / "manifest.json").write_text(
        '{"run_id":"RUN_B","system":"lifecycle","day_seconds":86400}\n', encoding="utf-8"
    )

    code, err = run_compare([str(dir_a), str(dir_b)], str(out_dir))
    assert (code, err) == (0, None)
    data = json.loads((out_dir / "compare.json").read_text(encoding="utf-8"))
    assert [r["day_seconds_source"] for r in data["runs"]] == ["unknown", "unknown"]


def test_compare_atomic_publish(tmp_path: Path) -> None:
    dir_a = tmp_path / "run_a"
    dir_b = tmp_path / "run_b"
    _setup_evidence(dir_a, "RUN_A", "agent", 100, 86400)
    _setup_evidence(dir_b, "RUN_B", "lifecycle", 100, 86400)

    # (a) outDir does not exist, commit rename fails -> outDir stays absent
    out_a = tmp_path / "out_a"

    def fail_commit_a(src: str, dst: str) -> None:
        if ".tmp-" in src and dst == str(out_a):
            raise OSError("injected commit rename failure")
        os.rename(src, dst)

    code, err = run_compare([str(dir_a), str(dir_b)], str(out_a), rename_fn=fail_commit_a)
    assert code == 1 and err is not None
    assert not out_a.exists()

    # (b) outDir exists empty, commit rename fails -> restored empty
    out_b = tmp_path / "out_b"
    out_b.mkdir()

    def fail_commit_b(src: str, dst: str) -> None:
        if ".tmp-" in src and dst == str(out_b):
            raise OSError("injected commit rename failure")
        os.rename(src, dst)

    code, err = run_compare([str(dir_a), str(dir_b)], str(out_b), rename_fn=fail_commit_b)
    assert code == 1 and err is not None
    assert list(out_b.iterdir()) == []

    # (c) Commit fails AND tmp cleanup fails -> error names .tmp- path
    out_c = tmp_path / "out_c"

    def fail_commit_c(src: str, dst: str) -> None:
        if ".tmp-" in src and dst == str(out_c):
            raise OSError("injected commit rename failure")
        os.rename(src, dst)

    def fail_rm_tmp(path: str) -> None:
        if ".tmp-" in path:
            raise OSError("injected removeAll failure")
        if Path(path).exists():
            shutil.rmtree(path)

    code, err = run_compare(
        [str(dir_a), str(dir_b)], str(out_c), rename_fn=fail_commit_c, remove_all_fn=fail_rm_tmp
    )
    assert code == 1 and err is not None
    assert ".tmp-" in err


def test_compare_cli(tmp_path: Path) -> None:
    dir_a = tmp_path / "run_a"
    dir_b = tmp_path / "run_b"
    out_dir = tmp_path / "compare_out"
    _setup_evidence(dir_a, "RUN_A", "agent", 100, 86400)
    _setup_evidence(dir_b, "RUN_B", "lifecycle", 100, 86400)

    out = io.StringIO()
    err = io.StringIO()
    assert (
        run_cli(
            ["compare", "--evidence", str(dir_a), "--out", str(out_dir)], stdout=out, stderr=err
        )
        == 2
    )
    assert (
        run_cli(
            [
                "compare",
                "--evidence",
                str(dir_a),
                "--evidence",
                str(dir_b),
                "--out",
                str(out_dir),
            ],
            stdout=out,
            stderr=err,
        )
        == 0
    )
    assert (out_dir / "compare.csv").exists()
    assert (out_dir / "compare.json").exists()


def test_compare_rejects_short_and_long_csv_rows(tmp_path: Path) -> None:
    dir_a = tmp_path / "run_a"
    dir_b = tmp_path / "run_b"
    out_dir = tmp_path / "compare_out"
    _setup_evidence(dir_a, "RUN_A", "agent", 100, 86400)
    _setup_evidence(dir_b, "RUN_B", "lifecycle", 100, 86400)

    # Short row
    summary_a = dir_a / "graphs" / "settle_summary.csv"
    orig_a = summary_a.read_text(encoding="utf-8")
    summary_a.write_text(orig_a + "truncated,row\n", encoding="utf-8")
    code, err = run_compare([str(dir_a), str(dir_b)], str(out_dir))
    assert code == 1 and err is not None
    assert "field" in err or "column" in err
    assert not out_dir.exists()

    # Long row
    summary_a.write_text(orig_a + ",".join(["x"] * 20) + "\n", encoding="utf-8")
    code, err = run_compare([str(dir_a), str(dir_b)], str(out_dir))
    assert code == 1 and err is not None
    assert "field" in err or "column" in err
    assert not out_dir.exists()


def test_compare_rejects_collect_incomplete_marker(tmp_path: Path) -> None:
    dir_a = tmp_path / "run_a"
    dir_b = tmp_path / "run_b"
    out_dir = tmp_path / "compare_out"
    # collect.incomplete MUST be rejected with exit 1 BEFORE any other check
    # (missing settle_summary.csv, non-empty --out dir).
    dir_a.mkdir()
    dir_b.mkdir()
    (dir_b / "collect.incomplete").write_text("", encoding="utf-8")
    out_dir.mkdir()
    (out_dir / "existing.txt").write_text("keep", encoding="utf-8")
    code, err = run_compare([str(dir_a), str(dir_b)], str(out_dir))
    assert code == 1 and err is not None
    assert "collect.incomplete" in err

    # Go evidence with post/ and no collect_errors.json stays readable.
    out_clean = tmp_path / "compare_go_compat"
    _setup_evidence(dir_a, "RUN_A", "agent", 100, 86400)
    _setup_evidence(dir_b, "RUN_B", "lifecycle", 100, 86400)
    (dir_b / "collect.incomplete").unlink()
    (dir_b / "post").mkdir()
    (dir_b / "post" / "containers_check.json").write_text("[]", encoding="utf-8")
    code, err = run_compare([str(dir_a), str(dir_b)], str(out_clean))
    assert (code, err) == (0, None)
