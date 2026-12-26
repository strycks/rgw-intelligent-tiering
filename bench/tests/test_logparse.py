# SPDX-License-Identifier: LGPL-2.1-or-later
"""Tests for agent, ingress, and transitiond log parsing."""

from __future__ import annotations

import io
import json
from datetime import UTC, datetime
from pathlib import Path

from rgw_tiering_bench.logparse import parse_log_line, parse_reader

FIXTURES_DIR = Path(__file__).parent / "fixtures"
REPO_ROOT = Path(__file__).resolve().parents[2]


def test_logparse_format_and_large_line() -> None:
    agent_line = (
        '2026-10-08T12:00:00.123456789Z {"event":"job","level":"info",'
        '"path":"cold_to_glacier","result":"committed","key_hex":"616263","duration_ms":15}'
    )
    entry, bad = parse_log_line(agent_line, "agent", 1)
    assert bad is None and entry is not None
    assert entry.event == "job"
    assert entry.payload["path"] == "cold_to_glacier"
    assert entry.timestamp == datetime(2026, 10, 8, 12, 0, 0, 123456, tzinfo=UTC)
    assert entry.timestamp_str == "2026-10-08T12:00:00.123456789Z"

    trans_line = (
        '2026-10-08T12:00:01.000000000Z {"event":"metrics","outcome_completed":42,'
        '"requests_timed_out":0}'
    )
    entry, bad = parse_log_line(trans_line, "transitiond", 2)
    assert bad is None and entry is not None
    assert entry.event == "metrics"

    ingress_line = (
        "2026-10-08T12:00:02.000000000Z [2026-10-08T12:00:02Z] INGRESS_METRICS: "
        '{"received_packets":100,"valid_events":95,"worker_queue_drop":0}'
    )
    entry, bad = parse_log_line(ingress_line, "ingress", 3)
    assert bad is None and entry is not None
    assert entry.event == "ingress_metrics"
    assert entry.payload["valid_events"] == 95

    bad_lines = [
        "not_a_timestamp",
        "2026-10-08T12:00:00Z not valid json",
        '2026-10-08T12:00:00Z {"no_event_field": true}',
        "2026-10-08T12:00:00Z [2026-10-08T12:00:02Z] BAD_PREFIX: {}",
    ]
    for idx, raw in enumerate(bad_lines):
        entry, bad = parse_log_line(raw, "agent", idx + 10)
        assert entry is None
        assert bad is not None and bad.line_num == idx + 10

    large_payload = "A" * (70 * 1024)
    large_line = f'2026-10-08T12:00:03.000000000Z {{"event":"large","data":"{large_payload}"}}'
    res = parse_reader(io.StringIO(large_line), "agent")
    assert len(res.entries) == 1
    assert res.entries[0].event == "large"
    assert len(res.entries[0].payload["data"]) == 70 * 1024


def test_source_log_fixtures_go_and_cpp() -> None:
    # Real C++ agent job log lines from agent/tests/fixtures/jobs.jsonl.
    jobs_path = REPO_ROOT / "agent" / "tests" / "fixtures" / "jobs.jsonl"
    raw_jobs = [
        f"2026-10-08T14:30:00.000000000Z {line}\n"
        for line in jobs_path.read_text(encoding="utf-8").splitlines()
        if line.strip()
    ]
    res_jobs = parse_reader(io.StringIO("".join(raw_jobs)), "agent")
    assert not res_jobs.unparsable
    assert len(res_jobs.entries) == len(raw_jobs)
    assert all(e.event == "job" for e in res_jobs.entries)
    assert res_jobs.entries[-1].payload["transition_outcome"] == "COMPLETED"
    assert res_jobs.entries[-1].payload["target"] == "COLD"

    # Real C++ transitiond metrics line matching transitiond/tests/metrics_test.cc.
    trans_cpp = (
        "2026-10-08T14:30:20.000000000Z "
        '{"event":"metrics","ts":"2026-09-24T10:00:00Z","ready":1,'
        '"outcome_completed":2,"queue_depth":1,"log_records_dropped":0,'
        '"log_write_errors":0,"requests_timed_out":0}'
    )
    res_trans = parse_reader(io.StringIO(trans_cpp), "transitiond")
    assert not res_trans.unparsable
    assert len(res_trans.entries) == 1
    assert res_trans.entries[0].payload["outcome_completed"] == 2
    assert res_trans.entries[0].payload["queue_depth"] == 1

    # Real C++ ingress metrics line matching ingress/src/metrics.cc.
    ing_cpp = (
        "2026-10-08T14:30:10.000000000Z [2026-10-08T14:30:10Z] INGRESS_METRICS: "
        '{"received_packets":500,"valid_events":500,"worker_queue_drop":0,'
        '"active_limit_drop":0,"delta_overflow_drop":0}'
    )
    res_ing = parse_reader(io.StringIO(ing_cpp), "ingress")
    assert not res_ing.unparsable
    assert len(res_ing.entries) == 1
    assert res_ing.entries[0].payload["valid_events"] == 500
    assert res_ing.entries[0].payload["worker_queue_drop"] == 0


def test_logparse_matches_go_golden_output() -> None:
    expected = json.loads((FIXTURES_DIR / "go_logparse.json").read_text(encoding="utf-8"))
    agent_sample = (
        '2026-10-08T12:00:00.123456789Z {"event":"job","level":"info",'
        '"path":"cold_to_glacier","result":"committed","key_hex":"616263","duration_ms":15}\n'
    )
    trans_sample = (
        '2026-10-08T12:00:01.000000000Z {"event":"metrics","outcome_completed":42,'
        '"queue_len":15,"requests_timed_out":0}\n'
    )
    ing_sample = (
        "2026-10-08T12:00:02.000000000Z [2026-10-08T12:00:02Z] INGRESS_METRICS: "
        '{"received_packets":100,"valid_events":95,"worker_queue_drop":0}\n'
    )
    actual = {
        "agent": parse_reader(io.StringIO(agent_sample), "agent").to_dict(),
        "transitiond": parse_reader(io.StringIO(trans_sample), "transitiond").to_dict(),
        "ingress": parse_reader(io.StringIO(ing_sample), "ingress").to_dict(),
        "bad_agent": parse_reader(
            io.StringIO("not_a_timestamp\n2026-10-08T12:00:00Z {}\n"), "agent"
        ).to_dict(),
    }
    assert actual == expected


def test_logparse_rejects_nan_infinity_and_float_overflow() -> None:
    bad_lines = [
        '2026-01-01T00:00:00Z {"event":"tick","v":1e400}',
        '2026-01-01T00:00:00Z {"event":"tick","v":-1e400}',
        '2026-01-01T00:00:00Z {"event":"tick","v":NaN}',
        '2026-01-01T00:00:00Z {"event":"tick","v":Infinity}',
        '2026-01-01T00:00:00Z {"event":"tick","v":-Infinity}',
        '2026-01-01T00:00:00Z {"event":"tick","v":' + ("9" * 400) + "}",
    ]
    for idx, line in enumerate(bad_lines, start=1):
        entry, bad = parse_log_line(line, "agent", idx)
        assert entry is None, f"line {idx} should be unparsable: {line}"
        assert bad is not None and bad.line_num == idx

    ing_bad = (
        '2026-01-01T00:00:00Z [2026-01-01T00:00:00Z] INGRESS_METRICS: {"received_packets":NaN}'
    )
    entry, bad = parse_log_line(ing_bad, "ingress", 1)
    assert entry is None and bad is not None

    # Integers above 2^53 stay exact (documented in ADR 0008).
    exact_line = '2026-01-01T00:00:00Z {"event":"tick","v":9007199254740993}'
    entry, bad = parse_log_line(exact_line, "agent", 1)
    assert bad is None and entry is not None
    assert entry.payload["v"] == 9007199254740993
