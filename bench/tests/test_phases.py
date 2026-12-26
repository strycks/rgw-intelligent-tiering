# SPDX-License-Identifier: LGPL-2.1-or-later
"""Tests for phases.jsonl recording, bounds computation, and error handling."""

from __future__ import annotations

from datetime import UTC, datetime
from pathlib import Path

import pytest

from rgw_tiering_bench.phases import PhaseRecord, Recorder, get_last_phase_bounds, read_all

FIXTURES_DIR = Path(__file__).parent / "fixtures"


def test_phases_bounds_and_rerun(tmp_path: Path) -> None:
    rec = Recorder(tmp_path)
    t1 = datetime(2026, 10, 8, 10, 0, 0, tzinfo=UTC)
    t2 = datetime(2026, 10, 8, 10, 5, 0, tzinfo=UTC)
    t3 = datetime(2026, 10, 8, 10, 10, 0, tzinfo=UTC)
    t4 = datetime(2026, 10, 8, 10, 20, 0, tzinfo=UTC)

    rec.record(PhaseRecord(phase="settle", event="start", ts=t1))
    rec.record(PhaseRecord(phase="settle", event="end", ts=t2, status="INTERRUPTED"))
    rec.mark("cluster notice")
    rec.record(PhaseRecord(phase="settle", event="start", ts=t3))

    records = read_all(tmp_path / "phases.jsonl")
    _, _, _, found = get_last_phase_bounds(records, "settle")
    assert not found

    rec.record(PhaseRecord(phase="settle", event="end", ts=t4, status="SETTLED"))
    rec.mark("another notice")

    records2 = read_all(tmp_path / "phases.jsonl")
    start, end, status, found = get_last_phase_bounds(records2, "settle")
    assert found
    assert start == t3
    assert end == t4
    assert status == "SETTLED"


def test_phases_large_line_and_corrupt_line_number(tmp_path: Path) -> None:
    large_dir = tmp_path / "large"
    large_rec = Recorder(large_dir)
    large_name = "A" * (70 * 1024)
    large_rec.mark(large_name)
    records = read_all(large_dir / "phases.jsonl")
    assert len(records) == 1
    assert records[0].name == large_name

    corrupt_file = tmp_path / "phases.jsonl"
    corrupt_file.write_text(
        '{"phase":"put","event":"start","ts":"2026-10-08T10:00:00Z"}\n'
        '{"phase":"put","event":"end","ts":"2026-10-08T10:05:00Z","status":"OK"}\n'
        '{"phase":"settle", NOT VALID JSON\n'
        '{"phase":"settle","event":"start","ts":"2026-10-08T10:10:00Z"}\n',
        encoding="utf-8",
    )
    with pytest.raises(ValueError, match=r"phases\.jsonl:3"):
        read_all(corrupt_file)

    assert read_all(tmp_path / "absent.jsonl") == []


def test_phases_matches_go_golden_file(tmp_path: Path) -> None:
    t1 = datetime(2026, 10, 8, 10, 0, 0, tzinfo=UTC)
    t_mark = datetime(2026, 10, 8, 10, 1, 0, tzinfo=UTC)
    t2 = datetime(2026, 10, 8, 10, 5, 0, tzinfo=UTC)
    rec = Recorder(tmp_path)
    rec.record(PhaseRecord(phase="settle", event="start", ts=t1))
    rec.record(PhaseRecord(phase="mark", ts=t_mark, name="cluster notice"))
    rec.record(PhaseRecord(phase="settle", event="end", ts=t2, status="SETTLED"))
    expected = (FIXTURES_DIR / "go_phases.jsonl").read_text(encoding="utf-8")
    assert (tmp_path / "phases.jsonl").read_text(encoding="utf-8") == expected


def test_phases_rejects_non_string_fields_and_keeps_nanoseconds(tmp_path: Path) -> None:
    bad = tmp_path / "bad.jsonl"
    bad.write_text('{"ts":"2026-01-01T00:00:00Z","phase":3}\n', encoding="utf-8")
    with pytest.raises(ValueError, match=r"bad\.jsonl:1"):
        read_all(bad)

    bad_status = tmp_path / "bad_status.jsonl"
    bad_status.write_text(
        '{"ts":"2026-01-01T00:00:00Z","phase":"settle","status":true}\n',
        encoding="utf-8",
    )
    with pytest.raises(ValueError, match=r"bad_status\.jsonl:1"):
        read_all(bad_status)

    nano = tmp_path / "nano.jsonl"
    nano.write_text(
        '{"phase":"put","event":"start","ts":"2026-01-01T00:00:00.000000001Z"}\n'
        '{"phase":"put","event":"end","ts":"2026-01-01T00:00:00.000000002Z","status":"OK"}\n',
        encoding="utf-8",
    )
    recs = read_all(nano)
    assert len(recs) == 2
    assert recs[0].ts_ns is not None and recs[1].ts_ns is not None
    assert recs[1].ts_ns - recs[0].ts_ns == 1

    rec_dir = tmp_path / "rt"
    recorder = Recorder(rec_dir)
    recorder.record(recs[0])
    recorder.record(recs[1])
    lines = (rec_dir / "phases.jsonl").read_text(encoding="utf-8").splitlines()
    assert "2026-01-01T00:00:00.000000001Z" in lines[0]
    assert "2026-01-01T00:00:00.000000002Z" in lines[1]

    from rgw_tiering_bench.phases import get_last_phase_bounds_ns

    start_ns, end_ns, status, found = get_last_phase_bounds_ns(recs, "put")
    assert found and status == "OK"
    assert start_ns is not None and end_ns is not None
    assert end_ns - start_ns == 1
